export module Katline:SyscallIPCReceive;

import CommonLib;
import KatlineAPI;
import :Scheduler;
import :SyscallKernelContract;

namespace Katline::Syscalls {

template<> struct Spec<SyscallNumber::IPCReceive> {
	static constexpr bool requires_current_thread = true;

	static auto call(Arch::Thread *thread, UserPtr<IPC::Message> out_message,
	    u64 flags) -> Result<void>
	{
		if (!(flags & static_cast<u64>(IPC::ReceiveFlag::MessagesOnly))) {
			auto notification {
				Arch::Scheduler::the().take_process_exit_notification(
				    thread->process),
			};
			if (notification)
				return copy_out(out_message, *notification);
		}
		if (flags & static_cast<u64>(IPC::ReceiveFlag::NotificationsOnly))
			return Result<void>::Err(ErrorsV::EmptyQueue {});

		return thread->process->ipc_message_queue.try_pop()
		    .ok_or(ErrorsV::EmptyQueue {})
		    .and_then([&](IPC::Message msg) -> Result<void> {
			    return copy_out(out_message, msg);
		    });
	}
};

}
