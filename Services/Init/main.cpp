#include "../ServiceProtocol.hpp"

import CommonLib;
import LibKatline;
import LibFileSystem;
import LibConfig;

namespace {

constexpr usize k_max_units { 32 };
constexpr usize k_max_dependencies { 8 };
enum class State { Pending, Starting, Ready, Stopping, Failed };

struct Unit {
	CL::StringView name {};
	CL::StringView executable {};
	CL::StringView mount {};
	CL::StringView requires_names[k_max_dependencies] {};
	usize dependencies[k_max_dependencies] {};
	usize dependency_count {};
	usize restarts {};
	u64 endpoint {};
	bool notify {};
	State state {};
};

char g_config[16 * 1024] {};
usize g_config_used {};
Unit g_units[k_max_units] {};
usize g_count {};

auto find_unit(CL::StringView name) -> usize
{
	for (usize i {}; i < g_count; ++i) {
		if (g_units[i].name.equals_ignore_case(name))
			return i;
	}
	return k_max_units;
}

auto parse_unit(CL::StringView name, CL::StringView source) -> bool
{
	if (name.is_empty() || g_count == k_max_units
	    || find_unit(name) != k_max_units)
		return false;
	for (usize i {}; i < name.size(); ++i) {
		auto const c { name.data()[i] };
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
		        || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
			return false;
	}
	auto &unit { g_units[g_count] };
	unit.name = name;
	auto const parsed { Config::parse(source) };
	if (parsed.is_err()) {
		auto const error { parsed.unwrap_err() };
		Katline::Syscalls::sys_debug_u64(0x494E0010, error.line);
		Katline::Syscalls::sys_debug_u64(0x494E0011, error.column);
		return false;
	}
	auto const &document { *parsed };
	auto const argument { document.get(document.root).first };
	auto const body { document.get(document.root).body };
	if (body == Config::none || document.get(body).kind != Config::Kind::Block
	    || document.get(argument).next != Config::none)
		return false;
	u64 seen {};
	for (auto entry { document.get(body).first }; entry != Config::none;
	    entry = document.get(entry).next) {
		auto const &field { document.get(entry) };
		if (field.kind != Config::Kind::Entry || field.first == Config::none)
			return false;
		auto const &value { document.get(field.first) };
		u64 bit {};
		if (field.text == CL::StringView { "executable" }) {
			bit = 1;
			if (value.kind != Config::Kind::Path
			    && value.kind != Config::Kind::String)
				return false;
			unit.executable = value.text;
		} else if (field.text == CL::StringView { "readiness" }) {
			bit = 2;
			if (value.kind != Config::Kind::String)
				return false;
			unit.notify = value.text == CL::StringView { "notify" };
			if (!unit.notify && value.text != CL::StringView { "spawn" })
				return false;
		} else if (field.text == CL::StringView { "restarts" }) {
			bit = 4;
			if (value.kind != Config::Kind::Number || value.text.size() != 1
			    || value.text.data()[0] < '0' || value.text.data()[0] > '9')
				return false;
			unit.restarts = static_cast<usize>(value.text.data()[0] - '0');
		} else if (field.text == CL::StringView { "mount" }) {
			bit = 8;
			if (value.kind == Config::Kind::String)
				unit.mount = value.text;
			else if (value.kind != Config::Kind::Nil)
				return false;
		} else if (field.text == CL::StringView { "requires" }) {
			bit = 16;
			if (value.kind != Config::Kind::Array)
				return false;
			for (auto dependency { value.first }; dependency != Config::none;
			    dependency = document.get(dependency).next) {
				auto const &item { document.get(dependency) };
				if (item.kind != Config::Kind::String
				    || unit.dependency_count == k_max_dependencies)
					return false;
				unit.requires_names[unit.dependency_count++] = item.text;
			}
		} else {
			return false;
		}
		if (seen & bit)
			return false;
		seen |= bit;
	}
	if ((seen & 3) != 3)
		return false;
	auto const path { FS::parse_path(unit.executable) };
	if (path.is_err() || !path->absolute
	    || path->prefix != CL::StringView { "initrd" }
	    || path->components.is_empty() || path->trailing_separator
	    || unit.executable == CL::StringView { Service::k_init_path })
		return false;
	if (!unit.mount.is_empty()) {
		auto const prefix { FS::parse_path(unit.mount) };
		if (prefix.is_err() || !prefix->absolute || prefix->trailing_separator
		    || !prefix->components.is_empty() || !unit.notify
		    || prefix->prefix == CL::StringView { "initrd" })
			return false;
		for (usize i {}; i < g_count; ++i) {
			if (g_units[i].mount == unit.mount)
				return false;
		}
	}
	++g_count;
	return true;
}

auto load_unit(FS::Client &filesystem, CL::StringView filename, usize name_size)
    -> bool
{
	constexpr usize directory_size { sizeof(Service::k_service_directory) - 1 };
	char path[FS::k_path_capacity] {};
	if (filename.size() > sizeof(path) - directory_size - 1
	    || name_size > sizeof(g_config) - g_config_used)
		return false;
	for (usize i {}; i < directory_size; ++i)
		path[i] = Service::k_service_directory[i];
	path[directory_size] = '/';
	for (usize i {}; i < filename.size(); ++i)
		path[directory_size + 1 + i] = filename.data()[i];

	auto *const name { g_config + g_config_used };
	for (usize i {}; i < name_size; ++i)
		name[i] = filename.data()[i];
	g_config_used += name_size;
	auto *const text { g_config + g_config_used };

	FS::FileHandle file {};
	FS::FileInfo info {};
	if (filesystem
	        .open({ path, directory_size + 1 + filename.size() },
	            FS::OpenMode::Read, file, info)
	        .is_err())
		return false;
	usize read {};
	bool const valid { info.kind == FS::Kind::File
		&& info.size <= sizeof(g_config) - g_config_used
		&& filesystem
		    .read(file,
		        CL::Span<u8> { reinterpret_cast<u8 *>(text), info.size }, read)
		    .is_ok()
		&& read == info.size };
	if (filesystem.close(file).is_err() || !valid)
		return false;
	g_config_used += read;
	return parse_unit({ name, name_size }, { text, read });
}

auto load_units(FS::Client &filesystem, FS::FileHandle directory) -> bool
{
	constexpr usize extension_size { sizeof(".conf") - 1 };
	for (;;) {
		FS::DirectoryEntry entry {};
		bool found {};
		if (filesystem.read_directory(directory, entry, found).is_err())
			return false;
		if (!found)
			return true;
		if (entry.info.kind != FS::Kind::File
		    || entry.name_size < extension_size)
			continue;
		auto const name_size { entry.name_size - extension_size };
		auto const extension { CL::StringView {
			entry.name + name_size, extension_size } };
		if (extension.equals_ignore_case(CL::StringView { ".conf" })
		    && !load_unit(
		        filesystem, { entry.name, entry.name_size }, name_size))
			return false;
	}
}

auto load_graph(u64 virtualfs) -> bool
{
	FS::Client filesystem { virtualfs };
	FS::FileHandle directory {};
	FS::FileInfo info {};
	if (filesystem
	        .open(Service::k_service_directory, FS::OpenMode::Read, directory,
	            info, {}, FS::OpenFlags { FS::OpenFlag::Directory })
	        .is_err())
		return false;
	bool const loaded { load_units(filesystem, directory) };
	if (filesystem.close(directory).is_err() || !loaded)
		return false;
	for (usize i {}; i < g_count; ++i) {
		auto &unit { g_units[i] };
		for (usize j {}; j < unit.dependency_count; ++j) {
			auto const dependency { find_unit(unit.requires_names[j]) };
			if (dependency == k_max_units)
				return false;
			unit.dependencies[j] = dependency;
		}
	}
	bool visited[k_max_units] {};
	for (usize count {}; count < g_count; ++count) {
		usize next {};
		for (; next < g_count; ++next) {
			if (visited[next])
				continue;
			auto const &unit { g_units[next] };
			bool satisfied { true };
			for (usize i {}; i < unit.dependency_count; ++i)
				satisfied &= visited[unit.dependencies[i]];
			if (satisfied)
				break;
		}
		if (next == g_count)
			return false;
		visited[next] = true;
	}
	return true;
}

void start(Unit &unit, u64 manager)
{
	auto mapping { FS::allocate() };
	if (!mapping.packet) {
		mapping.close();
		unit.state = State::Failed;
		return;
	}
	mapping.packet->path_size = unit.executable.size();
	for (usize i {}; i < unit.executable.size(); ++i)
		mapping.packet->path[i] = unit.executable.data()[i];
	auto const response { FS::exchange(manager,
		Katline::IPC::make_request(Service::Message::Start)
		    .handle<0>(mapping.handle)
		    .build()) };
	mapping.close();
	if (response.status || !response.args[0]) {
		Katline::Syscalls::sys_debug_u64(0x494E00FF, response.status);
		unit.state = State::Failed;
		return;
	}
	unit.endpoint = response.args[0];
	unit.state = unit.notify ? State::Starting : State::Ready;
}

void start_eligible(u64 manager)
{
	bool changed {};
	do {
		changed = false;
		for (usize i {}; i < g_count; ++i) {
			auto &unit { g_units[i] };
			if (unit.state != State::Pending)
				continue;
			bool ready { true };
			for (usize j {}; j < unit.dependency_count; ++j)
				ready &= g_units[unit.dependencies[j]].state == State::Ready;
			if (ready) {
				start(unit, manager);
				changed = true;
			}
		}
	} while (changed);
}

void handle(Katline::IPC::Message const &message, FS::Startup boot)
{
	auto const type { Katline::IPC::type_of<Service::Message>(message) };
	for (usize i {}; i < g_count; ++i) {
		auto &unit { g_units[i] };
		if (!unit.endpoint)
			continue;
		if (type == Service::Message::Ready && message.sender == unit.endpoint
		    && unit.state == State::Starting) {
			if (message.status
			    || (!unit.mount.is_empty()
			        && !FS::register_backend(
			            boot.virtualfs_endpoint, unit.endpoint, unit.mount))) {
				unit.state = State::Stopping;
				FS::exchange(boot.process_manager_endpoint,
				    Katline::IPC::make_request(Service::Message::Stop)
				        .arg<0>(unit.endpoint)
				        .build());
			} else {
				unit.state = State::Ready;
				Katline::Syscalls::sys_debug_u64(0x494E0002, unit.endpoint);
			}
			return;
		}
		if (type == Service::Message::ProcessExited
		    && message.sender == boot.process_manager_endpoint
		    && message.args[0] == unit.endpoint) {
			if (!unit.mount.is_empty())
				FS::unregister_backend(
				    boot.virtualfs_endpoint, unit.endpoint, unit.mount);
			unit.endpoint = 0;
			if (unit.restarts && unit.state != State::Stopping) {
				--unit.restarts;
				unit.state = State::Pending;
			} else {
				unit.state = State::Failed;
			}
			return;
		}
	}
}

void close_handles(Katline::IPC::Message const &message)
{
	for (auto handle : message.handles) {
		if (!handle.is_invalid())
			Katline::Syscalls::sys_handle_close(handle);
	}
}

}

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	auto const boot { FS::startup() };
	for (;;) {
		auto const message { FS::receive() };
		close_handles(message);
		if (message.sender == boot.loader_endpoint
		    && message.type == static_cast<u64>(Service::Message::ActivateInit))
			break;
	}
	if (!load_graph(boot.virtualfs_endpoint)) {
		Katline::Syscalls::sys_debug_u64(0x494E00FF, 1);
		return 1;
	}
	Katline::Syscalls::sys_debug_u64(0x494E0001, g_count);
	for (;;) {
		start_eligible(boot.process_manager_endpoint);
		auto const message { FS::receive() };
		close_handles(message);
		handle(message, boot);
	}
}
