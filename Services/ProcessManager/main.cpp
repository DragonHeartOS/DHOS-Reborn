#include "../ServiceProtocol.hpp"

import CommonLib;
import LibKatline;
import LibFileSystem;

namespace {

constexpr usize k_max_processes { 64 };
u64 g_processes[k_max_processes] {};
u64 g_init {};

auto find_process(u64 endpoint) -> u64 *
{
	for (auto &slot : g_processes) {
		if (slot == endpoint)
			return &slot;
	}
	return nullptr;
}

void close_handles(Katline::IPC::Message const &message)
{
	for (auto handle : message.handles) {
		if (!handle.is_invalid())
			Katline::Syscalls::sys_handle_close(handle);
	}
}

auto start(Katline::IPC::Message const &request, u64 loader, u64 &endpoint)
    -> u64
{
	auto *slot { find_process(0) };
	if (!slot || request.handles[0].is_invalid())
		return 1;
	auto const spawned { FS::exchange(loader,
		Katline::IPC::make_request(Service::Message::LoadService)
		    .handle<0>(request.handles[0])
		    .build()) };
	close_handles(spawned);
	if (spawned.status || !spawned.args[0])
		return spawned.status ? spawned.status : 1;
	endpoint = spawned.args[0];
	auto const watched { FS::exchange(0,
		Katline::IPC::make_request(Katline::KernelMessageType::WatchProcessExit)
		    .arg<0>(endpoint)
		    .build()) };
	if (watched.status) {
		FS::send(endpoint,
		    Katline::IPC::make_request(Service::Message::Shutdown).build());
		return 1;
	}
	*slot = endpoint;
	return 0;
}

}

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	auto const boot { FS::startup() };

	for (;;) {
		auto const request { FS::receive() };
		auto const type { Katline::IPC::type_of<Service::Message>(request) };
		if (!request.sender) {
			if (request.type
			        == static_cast<u64>(
			            Katline::KernelNotificationType::ProcessExited)
			    && request.args[0]) {
				if (auto *slot { find_process(request.args[0]) }) {
					*slot = 0;
					FS::send(g_init,
					    Katline::IPC::make_request(
					        Service::Message::ProcessExited)
					        .arg<0>(request.args[0])
					        .build());
				}
			}
			close_handles(request);
			continue;
		}
		u64 status { 1 };
		u64 endpoint {};
		if (type == Service::Message::AuthorizeInit && !g_init
		    && request.sender == boot.bootstrap_endpoint && request.args[0]) {
			g_init = request.args[0];
			status = 0;
		} else if (request.sender == g_init
		    && type == Service::Message::Start) {
			status = start(request, boot.loader_endpoint, endpoint);
		} else if (request.sender == g_init && type == Service::Message::Stop
		    && request.args[0] && find_process(request.args[0])) {
			status = FS::send(request.args[0],
			             Katline::IPC::make_request(Service::Message::Shutdown)
			                 .build())
			    ? 0
			    : 1;
		}
		close_handles(request);
		FS::send(request.sender,
		    Katline::IPC::make_reply(request, type, status)
		        .arg<0>(status ? 0 : endpoint)
		        .build());
	}
}
