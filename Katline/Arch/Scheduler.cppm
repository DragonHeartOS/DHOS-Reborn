export module Katline:Scheduler;

import CommonLib;
import :CPU;
import :ArchConstants;
import :Thread;
import :Debug;
import :GDT;
import :HandleManager;
import :MemoryObject;
import :Paging;
import :Sync;

export {
	namespace Katline::Arch {

	enum class IPCSendStatus : u8 {
		Ok,
		InvalidEndpoint,
		QueueFull,
	};

	struct IrqSavedRegisters {
		u64 rax {}, rbx {}, rcx {}, rdx {};
		u64 rsi {}, rdi {}, rbp {};
		u64 r8 {}, r9 {}, r10 {}, r11 {}, r12 {}, r13 {}, r14 {}, r15 {};
	};

	struct IrqStackFrame {
		u64 rip {};
		u64 cs {};
		u64 rflags {};
		u64 rsp {};
		u64 ss {};
	};

	struct Scheduler {
		void init();
		void init_current_cpu();
		auto create_process(Process *parent, u64 cr3) -> Process *;
		auto create_user_process(Process *parent) -> Process *;
		auto adopt_current_thread(
		    Process *process, uptr stack_base, usize stack_size) -> Thread *;
		auto make_thread(Process *process, uptr function_ptr,
		    bool add_to_list = true) -> Thread *;
		auto make_user_thread(Process *process, uptr function_ptr,
		    uptr user_stack_top, bool add_to_list = false) -> Thread *;
		auto start_thread(Thread *thread) -> bool;
		auto online_cpu_count() -> usize;
		void schedule();
		auto pick_next_thread() -> Thread *;
		auto current_thread() -> Thread *;
		void on_timer_tick();
		void on_timer_interrupt(IrqSavedRegisters *regs, IrqStackFrame *frame);
		void yield();
		void block_current();
		void unblock(Thread *thread);
		[[noreturn]] void thread_exit();
		auto process_by_endpoint(u64 endpoint) -> Process *;
		auto watch_process_exit(Process *observer, u64 endpoint, bool enabled)
		    -> bool;
		auto take_process_exit_notification(Process *observer)
		    -> CL::Option<IPC::Message>;
		auto send_ipc_message(u64 endpoint, IPC::Message &message)
		    -> IPCSendStatus;

		static auto the() -> Scheduler &;

	private:
		struct CPUState {
			u32 lapic_id {};
			Thread *current_thread {};
			Thread *idle_thread {};
			Thread *handoff_thread {};
			bool in_schedule {};
			bool online {};

			CL::ArrayList<Thread *> ready_threads;
			usize ready_head {};
			Sync::SpinLock queue_lock;
		};

		CL::LinkedList<Process *> m_processes;
		CL::ArrayList<Thread *> m_zombies;
		CL::ArrayList<CPUState *> m_cpus;
		Sync::SpinLock m_global_lock;
		bool m_global_initialized {};

		u64 m_pid_counter {};
		CL::Atomic<u64> m_endpoint_counter { 1 };
		u64 m_tid_counter {};
		usize m_next_cpu {};
		u32 m_default_slice_ticks { 1024 };

		auto local_lapic_id() const -> u32;
		auto find_cpu_state(u32 lapic_id) -> CPUState *;
		auto get_or_create_cpu_state(u32 lapic_id) -> CPUState *;
		auto current_cpu_state() -> CPUState *;
		auto is_in_ready_queue(CPUState const &cpu, Thread *thread) const
		    -> bool;
		void enqueue_ready(CPUState &cpu, Thread *thread);
		auto dequeue_ready(CPUState &cpu) -> Thread *;
		void compact_ready_queue_if_needed(CPUState &cpu);
		auto steal_thread_for_cpu(CPUState &cpu) -> Thread *;
		void reap_zombies();
		void clear_handoff_if_current(CPUState &cpu);
	};

	extern Process *k_process;

	}
}

namespace Katline::Arch {
[[noreturn]] void thread_entry_trampoline();
}

namespace Katline::Arch {

constexpr auto KERNEL_STACK_SIZE { 16'384 };
Process *k_process {};

void Scheduler::init()
{
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		if (!m_global_initialized) {
			Debug::print_formatted("[Scheduler] Initializing...\n");
			Debug::drain_logs();
			k_process = new Process {
				.parent = nullptr,
				.pid = { 0 },
				.handle_count = 0,
				.threads = {},
				.ipc_message_queue = {},
				.endpoint_id = 0,
				.cr3 = current_cr3(),
			};
			if (k_process->threads.reserve(8).is_err()
			    || k_process->mappings.reserve(64).is_err())
				return;
			k_process->ipc_message_queue.init();
			m_processes.push(k_process);
			m_global_initialized = true;
		}
	}

	init_current_cpu();
	Debug::print_formatted("[Scheduler] Scheduler initialized on CPU %d.\n",
	    static_cast<int>(local_lapic_id()));
	Debug::drain_logs();
}

auto Scheduler::the() -> Scheduler &
{
	static Scheduler instance {};
	return instance;
}

auto Scheduler::create_process(Process *parent, u64 cr3) -> Process *
{
	auto *process { new Process {} };
	if (process->threads.reserve(8).is_err()
	    || process->mappings.reserve(64).is_err()) {
		delete process;
		return nullptr;
	}
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		process->parent = parent;
		process->pid = { ++m_pid_counter };
		process->endpoint_id = m_endpoint_counter.fetch_add(1);
		process->cr3 = cr3;
		process->ipc_message_queue.init();
		m_processes.push(process);
	}
	return process;
}

auto Scheduler::create_user_process(Process *parent) -> Process *
{
	auto *root { Arch::Paging::clone_kernel_address_space() };
	if (!root)
		return nullptr;

	return create_process(parent, Arch::Paging::phys_address(root));
}

void Scheduler::init_current_cpu()
{
	auto lapic_id { local_lapic_id() };
	auto *cpu { get_or_create_cpu_state(lapic_id) };
	if (!cpu)
		return;

	if (!cpu->idle_thread) {
		auto *idle {
			make_thread(k_process, reinterpret_cast<uptr>(+[]() {
			    for (;;) {
				    asm volatile("sti");
				    asm volatile("hlt");
				    Scheduler::the().yield();
			    }
			}),
			    false),
		};
		if (idle)
			cpu->idle_thread = idle;
	}
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		cpu->online = cpu->idle_thread != nullptr;
	}

	Debug::print_formatted(
	    "[Scheduler] CPU %d online.\n", static_cast<int>(lapic_id));
	Debug::drain_logs();
}

auto Scheduler::online_cpu_count() -> usize
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	usize count {};
	for (usize i {}; i < m_cpus.size(); i++) {
		auto *cpu { m_cpus[i] };
		if (cpu && cpu->online)
			count++;
	}
	return count;
}

auto Scheduler::adopt_current_thread(
    Process *process, uptr stack_base, usize stack_size) -> Thread *
{
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return nullptr;

	auto *th { new Thread {} };

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		th->tid = { ++m_tid_counter };
	}
	th->tstate = ThreadState::Running;
	th->process = process;
	th->kernel_stack_base = stack_base;
	th->kernel_stack_size = stack_size;
	th->context = CPUContext {};
	th->context.rsp = current_rsp();
	th->context.rip = reinterpret_cast<uptr>(__builtin_return_address(0));
	th->context.cs = current_cs();
	th->context.ss = current_ss();
	th->context.ds = current_ss();
	th->context.es = current_ss();
	th->context.fs = current_ss();
	th->context.gs = current_ss();
	th->context.rflags = 0x202;
	th->slice_remaining = m_default_slice_ticks;
	th->stack_is_heap_allocated = false;
	th->home_lapic_id = cpu->lapic_id;
	th->last_lapic_id = cpu->lapic_id;

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		process->threads.push(th);
	}
	{
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		cpu->current_thread = th;
	}

	Debug::print_formatted("[Scheduler] CPU %d adopted thread ID %d.\n",
	    static_cast<int>(cpu->lapic_id), th->tid.id);
	Debug::drain_logs();
	return th;
}

auto Scheduler::make_thread(
    Process *process, uptr function_ptr, bool add_to_list) -> Thread *
{
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return nullptr;

	auto *th { new Thread {} };

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		th->tid = { ++m_tid_counter };
	}

	th->tstate = ThreadState::Ready;
	th->entry_point = function_ptr;
	th->process = process;

	th->kernel_stack_base = reinterpret_cast<uptr>(new u8[KERNEL_STACK_SIZE]);
	th->kernel_stack_size = KERNEL_STACK_SIZE;

	auto stack_top {
		(th->kernel_stack_base + th->kernel_stack_size) & ~0xFull,
	};

	stack_top -= 8;
	*reinterpret_cast<u64 *>(stack_top) = 0;

	th->context = CPUContext {};
	th->context.rsp = stack_top;
	th->context.rip = reinterpret_cast<uptr>(&thread_entry_trampoline);
	th->context.rflags = 0x202;
	th->context.cs = current_cs();
	th->context.ss = current_ss();
	th->context.ds = current_ss();
	th->context.es = current_ss();
	th->context.fs = current_ss();
	th->context.gs = current_ss();

	th->slice_remaining = m_default_slice_ticks;
	th->stack_is_heap_allocated = true;
	th->home_lapic_id = cpu->lapic_id;
	th->last_lapic_id = cpu->lapic_id;

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		process->threads.push(th);
	}

	if (add_to_list) {
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		enqueue_ready(*cpu, th);
	}

	Debug::print_formatted("[Scheduler] CPU %d created thread pid=%d tid=%d "
	                       "rip=0x%016x rsp=0x%016x entry=0x%016x\n",
	    static_cast<int>(cpu->lapic_id), process->pid.id, th->tid.id,
	    th->context.rip, th->context.rsp, th->entry_point);
	Debug::drain_logs();

	return th;
}

auto Scheduler::make_user_thread(Process *process, uptr function_ptr,
    uptr user_stack_top, bool add_to_list) -> Thread *
{
	auto *cpu { current_cpu_state() };
	if (!cpu || !process || !function_ptr || !user_stack_top)
		return nullptr;

	auto *th { new Thread {} };

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		th->tid = { ++m_tid_counter };
	}

	th->tstate = ThreadState::Created;
	th->entry_point = function_ptr;
	th->process = process;

	th->kernel_stack_base = reinterpret_cast<uptr>(new u8[KERNEL_STACK_SIZE]);
	th->kernel_stack_size = KERNEL_STACK_SIZE;

	auto stack_top { user_stack_top & ~0xFull };
	stack_top -= 8;

	th->context = CPUContext {};
	th->context.rsp = stack_top;
	th->context.rip = function_ptr;
	th->context.rflags = 0x202;
	th->context.cs = user_code_selector;
	th->context.ss = user_data_selector;
	th->context.ds = user_data_selector;
	th->context.es = user_data_selector;
	th->context.fs = user_data_selector;
	th->context.gs = user_data_selector;

	th->slice_remaining = m_default_slice_ticks;
	th->stack_is_heap_allocated = true;
	th->home_lapic_id = cpu->lapic_id;
	th->last_lapic_id = cpu->lapic_id;

	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		process->threads.push(th);
	}

	if (add_to_list && th->tstate == ThreadState::Ready) {
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		enqueue_ready(*cpu, th);
	}

	Debug::print_formatted("[Scheduler] CPU %d created user thread pid=%d "
	                       "tid=%d rip=0x%016x rsp=0x%016x entry=0x%016x\n",
	    static_cast<int>(cpu->lapic_id), process->pid.id, th->tid.id,
	    th->context.rip, th->context.rsp, th->entry_point);
	Debug::drain_logs();

	return th;
}

auto Scheduler::start_thread(Thread *thread) -> bool
{
	CPUState *cpu {};
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		if (!thread || thread->tstate != ThreadState::Created
		    || thread->process->state == ProcessState::Dead)
			return false;
		for (usize i {}; i < m_cpus.size(); ++i) {
			auto index { (m_next_cpu + i) % m_cpus.size() };
			if (m_cpus[index] && m_cpus[index]->online) {
				cpu = m_cpus[index];
				m_next_cpu = (index + 1) % m_cpus.size();
				break;
			}
		}
		if (!cpu)
			return false;
		thread->home_lapic_id = cpu->lapic_id;
		thread->tstate = ThreadState::Ready;
	}

	Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
	enqueue_ready(*cpu, thread);
	return true;
}

void Scheduler::schedule()
{
	Sync::ScopedIrqDisable irq_guard {};
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return;

	clear_handoff_if_current(*cpu);

	Thread *prev {};
	Thread *next {};

	{
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		if (cpu->in_schedule)
			return;
		cpu->in_schedule = true;

		prev = cpu->current_thread;
		if (prev && prev->tstate == ThreadState::Running
		    && prev != cpu->idle_thread && prev->process != k_process) {
			prev->tstate = ThreadState::Ready;
			cpu->handoff_thread = prev;
			enqueue_ready(*cpu, prev);
		}

		next = dequeue_ready(*cpu);
	}

	if (!next)
		next = steal_thread_for_cpu(*cpu);

	{
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		if (!next)
			next = dequeue_ready(*cpu);
		if (!next)
			next = cpu->idle_thread;

		if (cpu->current_thread == next) {
			next->tstate = ThreadState::Running;
			next->slice_remaining = m_default_slice_ticks;
			cpu->handoff_thread = nullptr;
			cpu->in_schedule = false;
			return;
		}

		prev = cpu->current_thread;
		next->tstate = ThreadState::Running;
		next->slice_remaining = m_default_slice_ticks;
		next->last_lapic_id = cpu->lapic_id;
		cpu->current_thread = next;
		Debug::print_formatted(
		    "[Scheduler] schedule switch cpu=%d prev_pid=%d prev_tid=%d "
		    "next_pid=%d next_tid=%d next_cs=0x%x\n",
		    static_cast<int>(cpu->lapic_id),
		    prev && prev->process ? static_cast<int>(prev->process->pid.id)
		                          : -1,
		    prev ? static_cast<int>(prev->tid.id) : -1,
		    next && next->process ? static_cast<int>(next->process->pid.id)
		                          : -1,
		    next ? static_cast<int>(next->tid.id) : -1,
		    next ? static_cast<unsigned>(next->context.cs) : 0u);
		Debug::drain_logs();
		cpu->in_schedule = false;
	}

	if (next->process && next->process->cr3 != current_cr3())
		load_cr3(next->process->cr3);

	set_kernel_stack_for_current_cpu(
	    next->kernel_stack_base + next->kernel_stack_size);
	if (next->context.cs == user_code_selector)
		prepare_gs_for_user_entry();
	else
		prepare_gs_for_kernel_entry();
	CPUContext::switch_to(prev ? &prev->context : nullptr, &next->context);
}

auto Scheduler::pick_next_thread() -> Thread *
{
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return nullptr;

	{
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		auto *local_next { dequeue_ready(*cpu) };
		if (local_next)
			return local_next;
	}

	return steal_thread_for_cpu(*cpu);
}

auto Scheduler::current_thread() -> Thread *
{
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return nullptr;
	clear_handoff_if_current(*cpu);
	return cpu->current_thread;
}

void Scheduler::on_timer_tick()
{
	reap_zombies();

	auto *cpu { current_cpu_state() };
	if (!cpu)
		return;

	clear_handoff_if_current(*cpu);

	auto *current { cpu->current_thread };
	if (!current || current->tstate != ThreadState::Running)
		return;
	if (current == cpu->idle_thread)
		current->slice_remaining = 0;

	if (current->slice_remaining > 0)
		current->slice_remaining--;

	if (current->slice_remaining == 0) {
		schedule();
	}
}

void Scheduler::on_timer_interrupt(
    IrqSavedRegisters *regs, IrqStackFrame *frame)
{
	reap_zombies();

	auto *cpu { current_cpu_state() };
	if (!cpu || !regs || !frame)
		return;

	clear_handoff_if_current(*cpu);

	auto *current { cpu->current_thread };
	if (!current || current->tstate != ThreadState::Running)
		return;
	if (current == cpu->idle_thread)
		current->slice_remaining = 0;

	if (current->slice_remaining > 0)
		current->slice_remaining--;

	if (current->slice_remaining != 0)
		return;

	auto const can_preempt_from_irq {
		current == cpu->idle_thread || (frame->cs & 0x3u) == 3,
	};
	if (!can_preempt_from_irq) {
		current->slice_remaining = m_default_slice_ticks;
		return;
	}

	Thread *prev {};
	Thread *next {};

	{
		Sync::ScopedIrqSpinLock guard { cpu->queue_lock };
		if (cpu->in_schedule)
			return;
		cpu->in_schedule = true;

		prev = cpu->current_thread;
		if (prev && prev->tstate == ThreadState::Running
		    && prev != cpu->idle_thread && prev->process != k_process) {
			prev->tstate = ThreadState::Ready;
			cpu->handoff_thread = prev;
			enqueue_ready(*cpu, prev);
		}

		next = dequeue_ready(*cpu);

		if (!next)
			next = prev;

		if (next) {
			next->tstate = ThreadState::Running;
			next->slice_remaining = m_default_slice_ticks;
			next->last_lapic_id = cpu->lapic_id;
			auto const prev_tid = cpu->current_thread->tid;
			cpu->current_thread = next;
			if (prev != next) {
				Debug::print_formatted(
				    "[Scheduler] irq switch cpu=%d prev_pid=%d prev_tid=%d "
				    "next_pid=%d next_tid=%d next_cs=0x%x prev_thread=0x%x\n",
				    static_cast<int>(cpu->lapic_id),
				    prev && prev->process ? static_cast<int>(prev->process->pid.id)
				                          : -1,
				    prev ? static_cast<int>(prev->tid.id) : -1,
				    next && next->process ? static_cast<int>(next->process->pid.id)
				                          : -1,
				    next ? static_cast<int>(next->tid.id) : -1,
				    next ? static_cast<unsigned>(next->context.cs) : 0u, prev_tid);
				Debug::drain_logs();
			}
		}

		cpu->in_schedule = false;
	}

	if (!prev || !next || prev == next)
		return;

	prev->context.rax = regs->rax;
	prev->context.rbx = regs->rbx;
	prev->context.rcx = regs->rcx;
	prev->context.rdx = regs->rdx;
	prev->context.rsi = regs->rsi;
	prev->context.rdi = regs->rdi;
	prev->context.rbp = regs->rbp;
	prev->context.rsp = frame->rsp;
	prev->context.r8 = regs->r8;
	prev->context.r9 = regs->r9;
	prev->context.r10 = regs->r10;
	prev->context.r11 = regs->r11;
	prev->context.r12 = regs->r12;
	prev->context.r13 = regs->r13;
	prev->context.r14 = regs->r14;
	prev->context.r15 = regs->r15;
	prev->context.rip = frame->rip;
	prev->context.rflags = frame->rflags;
	prev->context.cs = frame->cs;
	prev->context.ss = frame->ss;

	if (next->process && next->process->cr3 != current_cr3())
		load_cr3(next->process->cr3);

	set_kernel_stack_for_current_cpu(
	    next->kernel_stack_base + next->kernel_stack_size);
	if (next->context.cs == user_code_selector)
		prepare_gs_for_user_entry();
	else
		prepare_gs_for_kernel_entry();

	regs->rax = next->context.rax;
	regs->rbx = next->context.rbx;
	regs->rcx = next->context.rcx;
	regs->rdx = next->context.rdx;
	regs->rsi = next->context.rsi;
	regs->rdi = next->context.rdi;
	regs->rbp = next->context.rbp;
	regs->r8 = next->context.r8;
	regs->r9 = next->context.r9;
	regs->r10 = next->context.r10;
	regs->r11 = next->context.r11;
	regs->r12 = next->context.r12;
	regs->r13 = next->context.r13;
	regs->r14 = next->context.r14;
	regs->r15 = next->context.r15;
	frame->rip = next->context.rip;
	frame->cs = next->context.cs;
	frame->rflags = next->context.rflags;
	frame->rsp = next->context.rsp;
	frame->ss = next->context.ss;
}

void Scheduler::yield() { schedule(); }

void Scheduler::block_current()
{
	auto *cpu { current_cpu_state() };
	if (!cpu)
		return;

	auto *current { cpu->current_thread };
	if (current)
		current->tstate = ThreadState::Blocked;
	schedule();
}

void Scheduler::unblock(Thread *thread)
{
	if (!thread || thread->tstate != ThreadState::Blocked)
		return;

	thread->tstate = ThreadState::Ready;

	CPUState *target_cpu {};
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		target_cpu = find_cpu_state(thread->home_lapic_id);
		if (!target_cpu || !target_cpu->online)
			target_cpu = find_cpu_state(local_lapic_id());
	}
	if (!target_cpu)
		return;

	Sync::ScopedIrqSpinLock queue_guard { target_cpu->queue_lock };
	enqueue_ready(*target_cpu, thread);
}

[[noreturn]] void Scheduler::thread_exit()
{
	auto *cpu { current_cpu_state() };
	if (!cpu) {
		for (;;)
			asm volatile("hlt");
	}

	auto *current { cpu->current_thread };
	if (current == cpu->idle_thread) {
		for (;;)
			asm volatile("hlt");
	}
	if (current) {
		Debug::print_formatted(
		    "[Scheduler] thread_exit pid=%d tid=%d state=%d entry=0x%016x\n",
		    current->process ? static_cast<int>(current->process->pid.id) : -1,
		    static_cast<int>(current->tid.id),
		    static_cast<int>(current->tstate), current->entry_point);
		Debug::drain_logs();
		Sync::ScopedIrqSpinLock global_guard { m_global_lock };
		current->tstate = ThreadState::Dead;
		auto *process { current->process };
		bool alive {};
		for (usize i {}; i < process->threads.size(); ++i) {
			auto *thread { process->threads[i] };
			if (thread->tstate != ThreadState::Dead) {
				alive = true;
				break;
			}
		}
		if (!alive && process != k_process)
			process->state = ProcessState::Dead;
		m_zombies.push(current);
	}
	schedule();
	for (;;)
		asm volatile("hlt");
}

auto Scheduler::send_ipc_message(u64 endpoint, IPC::Message &message)
    -> IPCSendStatus
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	auto const recipient { m_processes.iter().find_if([&](auto *process) {
		return process->endpoint_id == endpoint && process->state != ProcessState::Dead;
	}) };
	if (!recipient)
		return IPCSendStatus::InvalidEndpoint;

	return (*recipient)->ipc_message_queue.try_push(message)
	    ? IPCSendStatus::Ok
	    : IPCSendStatus::QueueFull;
}

auto Scheduler::process_by_endpoint(u64 endpoint) -> Process *
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	auto process_opt {
		m_processes.iter().find_if(
		    [&](auto v) { return v->endpoint_id == endpoint; }),
	};
	return process_opt ? *process_opt : nullptr;
}

auto Scheduler::local_lapic_id() const -> u32 { return current_lapic_id(); }

auto Scheduler::watch_process_exit(
    Process *observer, u64 endpoint, bool enabled) -> bool
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	if (!observer)
		return false;
	for (usize i {}; i < observer->exit_watches.size(); ++i) {
		if (observer->exit_watches[i]->endpoint_id != endpoint)
			continue;
		if (!enabled) {
			observer->exit_watches[i]
			    = observer->exit_watches[observer->exit_watches.size() - 1];
			observer->exit_watches.pop();
		}
		return true;
	}
	if (!enabled)
		return true;
	auto processes { m_processes.iter() };
	while (auto entry { processes.next() }) {
		auto *process { *entry };
		if (process->endpoint_id != endpoint || process == observer
		    || process == k_process)
			continue;
		if (observer->exit_watches.size() >= 256
		    || observer->exit_watches.reserve(observer->exit_watches.size() + 1)
		        .is_err())
			return false;
		observer->exit_watches.push(process);
		return true;
	}
	return false;
}

auto Scheduler::take_process_exit_notification(Process *observer)
    -> CL::Option<IPC::Message>
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	for (usize i {}; i < observer->exit_watches.size(); ++i) {
		auto *process { observer->exit_watches[i] };
		if (process->state != ProcessState::Dead)
			continue;
		IPC::Message message {};
		message.type = static_cast<u64>(KernelNotificationType::ProcessExited);
		message.args[0] = process->endpoint_id;
		observer->exit_watches[i]
		    = observer->exit_watches[observer->exit_watches.size() - 1];
		observer->exit_watches.pop();
		return message;
	}
	return {};
}

auto Scheduler::find_cpu_state(u32 lapic_id) -> CPUState *
{
	for (usize i {}; i < m_cpus.size(); i++) {
		auto *cpu { m_cpus[i] };
		if (cpu && cpu->lapic_id == lapic_id)
			return cpu;
	}
	return nullptr;
}

auto Scheduler::get_or_create_cpu_state(u32 lapic_id) -> CPUState *
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	auto *existing { find_cpu_state(lapic_id) };
	if (existing)
		return existing;

	auto *created { new CPUState {} };
	created->lapic_id = lapic_id;
	m_cpus.push(created);
	return created;
}

auto Scheduler::current_cpu_state() -> CPUState *
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	return find_cpu_state(local_lapic_id());
}

auto Scheduler::is_in_ready_queue(CPUState const &cpu, Thread *thread) const
    -> bool
{
	if (!thread)
		return false;

	for (usize i { cpu.ready_head }; i < cpu.ready_threads.size(); i++) {
		if (cpu.ready_threads[i] == thread)
			return true;
	}
	return false;
}

void Scheduler::enqueue_ready(CPUState &cpu, Thread *thread)
{
	if (!thread || thread == cpu.idle_thread)
		return;
	if (thread->tstate != ThreadState::Ready)
		return;
	if (is_in_ready_queue(cpu, thread))
		return;
	cpu.ready_threads.push(thread);
}

auto Scheduler::dequeue_ready(CPUState &cpu) -> Thread *
{
	while (cpu.ready_head < cpu.ready_threads.size()) {
		auto *candidate { cpu.ready_threads[cpu.ready_head++] };
		if (!candidate)
			continue;
		if (candidate == cpu.idle_thread)
			continue;
		if (candidate->tstate != ThreadState::Ready)
			continue;
		compact_ready_queue_if_needed(cpu);
		return candidate;
	}

	compact_ready_queue_if_needed(cpu);
	return nullptr;
}

void Scheduler::compact_ready_queue_if_needed(CPUState &cpu)
{
	if (!cpu.ready_head)
		return;
	if (cpu.ready_head < 64 && cpu.ready_head * 2 < cpu.ready_threads.size())
		return;

	auto remaining { cpu.ready_threads.size() - cpu.ready_head };
	usize out {};
	for (usize i {}; i < remaining; i++) {
		auto *candidate { cpu.ready_threads[cpu.ready_head + i] };
		if (candidate)
			cpu.ready_threads[out++] = candidate;
	}
	while (cpu.ready_threads.size() > out)
		cpu.ready_threads.pop();
	cpu.ready_head = 0;
}

auto Scheduler::steal_thread_for_cpu(CPUState &cpu) -> Thread *
{
	CL::ArrayList<CPUState *> candidates;
	{
		Sync::ScopedIrqSpinLock guard { m_global_lock };
		for (usize i {}; i < m_cpus.size(); i++) {
			auto *victim { m_cpus[i] };
			if (!victim || victim == &cpu || !victim->online)
				continue;
			candidates.push(victim);
		}
	}

	for (usize i {}; i < candidates.size(); i++) {
		auto *victim { candidates[i] };
		if (!victim)
			continue;

		Thread *stolen {};
		{
			Sync::ScopedIrqSpinLock victim_guard { victim->queue_lock };

			for (usize idx { victim->ready_threads.size() };
			    idx > victim->ready_head; idx--) {
				auto slot { idx - 1 };
				auto *candidate { victim->ready_threads[slot] };

				if (!candidate)
					continue;
				if (candidate == victim->idle_thread)
					continue;
				if (candidate == victim->handoff_thread)
					continue;
				if (candidate->tstate != ThreadState::Ready)
					continue;

				victim->ready_threads[slot] = nullptr;
				stolen = candidate;
				break;
			}

			compact_ready_queue_if_needed(*victim);
		}

		if (stolen) {
			stolen->home_lapic_id = cpu.lapic_id;
			stolen->last_lapic_id = cpu.lapic_id;
			return stolen;
		}
	}

	return nullptr;
}

void Scheduler::reap_zombies()
{
	Sync::ScopedIrqSpinLock guard { m_global_lock };
	if (m_zombies.is_empty())
		return;

	CL::ArrayList<Thread *> survivors;
	m_zombies.iter().for_each([&](auto *thread) {
		if (!thread)
			return;
		survivors.push(thread);
	});
	m_zombies = CL::move(survivors);
}

void Scheduler::clear_handoff_if_current(CPUState &cpu)
{
	auto *current { cpu.current_thread };
	if (!current)
		return;

	Sync::ScopedIrqSpinLock guard { cpu.queue_lock };
	cpu.handoff_thread = nullptr;
}

[[noreturn]] void thread_entry_trampoline()
{
	auto *thread { Scheduler::the().current_thread() };
	if (!thread)
		Scheduler::the().thread_exit();

	auto entry { reinterpret_cast<void (*)()>(thread->entry_point) };
	entry();
	Scheduler::the().thread_exit();
}

}
