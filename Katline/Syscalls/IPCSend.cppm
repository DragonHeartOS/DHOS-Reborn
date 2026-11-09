export module Katline:SyscallIPCSend;

import CommonLib;
import KatlineAPI;
import :Runtime;
import :Scheduler;
import :HandleManager;
import :SyscallKernelContract;

namespace Katline::Syscalls {

static CL::Atomic<u64> g_id_counter {};

template<> struct Spec<SyscallNumber::IPCSend> {
	static constexpr bool requires_current_thread = true;

	static auto call(Arch::Thread *thread, u64 endpoint,
	    UserPtrConst<IPC::Message> message, u64 flags) -> Result<void>
	{
		auto &sched { Arch::Scheduler::the() };

		CL::ignore_unused(flags);
		// We need the process list from the scheduler, that's why it's there
		// and not here.
		return copy_in(message).and_then([&](IPC::Message msg) -> Result<void> {
			msg.sender = thread->process->endpoint_id;
			msg.id = g_id_counter.fetch_add(1);

			if (endpoint == 0) {
				if (!Katline::kernel_handle_ipc_message(msg))
					return Result<void>::Err(ErrorsV::InvalidArgument {});
				return Result<void>::Ok();
			}

			auto *recipient { sched.process_by_endpoint(endpoint) };
			if (!recipient)
				return Result<void>::Err(ErrorsV::InvalidArgument {});
			auto &handles { Arch::HandleManager::the() };
			Handle copied[4] {};
			for (usize i {}; i < 4; ++i) {
				if (msg.handles[i].is_invalid())
					continue;
				copied[i] = handles.duplicate_memory_for(
				    thread->process, msg.handles[i], recipient);
				if (copied[i].is_invalid()) {
					for (usize j {}; j < i; ++j) {
						if (!copied[j].is_invalid())
							handles.close(recipient, copied[j]);
					}
					return Result<void>::Err(ErrorsV::InvalidArgument {});
				}
				msg.handles[i] = copied[i];
			}
			auto const status { sched.send_ipc_message(endpoint, msg) };
			if (status != Arch::IPCSendStatus::Ok) {
				for (auto handle : copied) {
					if (!handle.is_invalid())
						handles.close(recipient, handle);
				}
			}
			if (status == Arch::IPCSendStatus::InvalidEndpoint)
				return Result<void>::Err(ErrorsV::InvalidArgument {});
			if (status == Arch::IPCSendStatus::QueueFull)
				return Result<void>::Err(ErrorsV::QueueFull {});

			return Result<void>::Ok();
		});
	}
};

}
