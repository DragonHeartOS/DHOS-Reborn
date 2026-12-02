export module LibFileSystem;

export import :Path;

import CommonLib;
import LibKatline;

export namespace FS {

constexpr u64 k_protocol_version { 6 };
constexpr u64 k_startup_address { 0x00000000ffe00000ull };
constexpr usize k_data_capacity { 2560 };
constexpr u64 k_service_shutdown { 0x10b };

enum class Operation : u64 {
	Open = 0x200,
	Create,
	Remove,
	Rename,
	Link,
	Symlink,
	Register,
	Stat,
	Read,
	Write,
	ReadDirectory,
	Truncate,
	Assign,
	Close,
	Seek,
	CloseAll,
	Fallocate,
	Fsync,
	Readlink,
	Statfs,
	Sync,
	SetMountManager,
	Unregister,
};

namespace StatusV {
struct InvalidRequest { };
struct InvalidPath { };
struct NotFound { };
struct AlreadyExists { };
struct NotDirectory { };
struct IsDirectory { };
struct ReadOnly { };
struct NoSpace { };
struct NotEmpty { };
struct CorruptFilesystem { };
struct Unavailable { };
struct PermissionDenied { };
struct Unsupported { };
struct InvalidHandle { };
struct InvalidOffset { };
struct IOError { };
struct CrossDevice { };
struct TooManySymlinks { };
struct NoData { };
}

using Status = CL::Error<StatusV::InvalidRequest, StatusV::InvalidPath,
    StatusV::NotFound, StatusV::AlreadyExists, StatusV::NotDirectory,
    StatusV::IsDirectory, StatusV::ReadOnly, StatusV::NoSpace,
    StatusV::NotEmpty, StatusV::CorruptFilesystem, StatusV::Unavailable,
    StatusV::PermissionDenied, StatusV::Unsupported, StatusV::InvalidHandle,
    StatusV::InvalidOffset, StatusV::IOError, StatusV::CrossDevice,
    StatusV::TooManySymlinks, StatusV::NoData>;
template<typename T = void> using Result = CL::Result<T, Status>;

auto encode_status(Result<> const &result) -> u64;
auto decode_status(u64 code) -> Result<>;

enum class Kind : u8 { File, Directory, Symlink };
enum class RemoveMode : u8 { Any, File, Directory };

enum class OpenMode : u8 { Read = 1, Write = 2, ReadWrite = 3 };
enum class SeekOrigin : u8 { Begin, Current, End, Data, Hole };

enum class AllocationFlag : u8 {
	KeepSize = 1u << 0,
	PunchHole = 1u << 1,
	CollapseRange = 1u << 3,
	ZeroRange = 1u << 4,
	InsertRange = 1u << 5,
};
using AllocationFlags = CL::Flags<AllocationFlag>;

enum class OpenFlag : u8 {
	Create = 1u << 0,
	Exclusive = 1u << 1,
	Truncate = 1u << 2,
	Append = 1u << 3,
	Directory = 1u << 4,
	NoFollow = 1u << 5,
};
using OpenFlags = CL::Flags<OpenFlag>;

struct ObjectID {
	u64 value {};
};

struct FileHandle {
	u64 value {};
};

struct FileInfo {
	u64 size {};
	Kind kind {};
	bool read_only {};
	u64 inode {};
	u64 links {};
	u64 allocated_size {};
};

struct FileSystemInfo {
	u64 block_size {};
	u64 blocks {};
	u64 free_blocks {};
	u64 nodes {};
	u64 free_nodes {};
	u64 max_name_size { k_path_capacity };
	bool read_only {};
};

struct DirectoryEntry {
	FileInfo info {};
	usize name_size {};
	char name[k_path_capacity] {};
};

/// Filesystem drivers expose volume-relative objects through this interface;
/// VirtualFS handles mount resolution and per-client handles and positions.
struct IFileSystem {
	virtual ~IFileSystem() = default;
	virtual auto open(CL::StringView path, ObjectID &object, FileInfo &info)
	    -> Result<>
	    = 0;
	virtual auto close(ObjectID object) -> Result<> = 0;
	virtual auto stat(ObjectID object, FileInfo &info) -> Result<> = 0;
	// Partial transfers remain valid on error so callers do not repeat writes.
	virtual auto read(ObjectID object, u64 offset, CL::Span<u8> data,
	    usize &transferred) -> Result<>
	    = 0;
	virtual auto write(ObjectID object, u64 offset, CL::Span<u8 const> data,
	    usize &transferred) -> Result<>
	    = 0;
	virtual auto truncate(ObjectID object, u64 size) -> Result<> = 0;
	virtual auto read_directory(ObjectID object, u64 index,
	    DirectoryEntry &entry, bool &found) -> Result<>
	    = 0;
	virtual auto create(CL::StringView path, Kind kind) -> Result<> = 0;
	virtual auto remove(CL::StringView path, RemoveMode mode = RemoveMode::Any)
	    -> Result<>
	    = 0;
	virtual auto fallocate(ObjectID object, u64 offset, u64 length,
	    AllocationFlags flags) -> Result<>
	    = 0;
	virtual auto fsync(ObjectID object) -> Result<> = 0;
	virtual auto rename(CL::StringView from, CL::StringView to) -> Result<> = 0;
	virtual auto link(CL::StringView from, CL::StringView to) -> Result<> = 0;
	virtual auto symlink(CL::StringView target, CL::StringView path) -> Result<>
	    = 0;
	virtual auto readlink(ObjectID object, CL::Span<char> target, usize &size)
	    -> Result<>
	    = 0;
	virtual auto statfs(FileSystemInfo &info) -> Result<> = 0;
	virtual auto sync() -> Result<> = 0;
};

auto seek(FileInfo const &info, u64 current, i64 displacement,
    SeekOrigin origin, u64 &position) -> Result<>;

struct Startup {
	u64 bootstrap_endpoint;
	u64 virtualfs_endpoint;
	u64 loader_endpoint;
	u64 process_manager_endpoint;
	u64 supervisor_endpoint;
};

struct Packet {
	u64 version { k_protocol_version };
	u64 path_size {};
	u64 offset {};
	u64 size {};
	u64 file_size {};
	Kind kind {};
	u64 flags {};
	u64 working_directory_size {};
	u64 file_handle {};
	u64 object_id {};
	u64 transferred {};
	OpenMode mode { OpenMode::Read };
	SeekOrigin origin { SeekOrigin::Begin };
	i64 displacement {};
	bool read_only {};
	u64 inode {};
	u64 links {};
	u64 allocated_size {};
	u64 length {};
	AllocationFlags allocation_flags {};
	OpenFlags open_flags {};
	RemoveMode remove_mode {};
	bool positioned {};
	FileSystemInfo filesystem_info {};
	char path[k_path_capacity] {};
	char working_directory[k_path_capacity] {};
	u8 data[k_data_capacity] {};
};

static_assert(sizeof(Packet) <= 4096);

struct Mapping {
	Katline::Handle handle {};
	Packet *packet {};

	auto close() -> void;
};

auto send(u64 endpoint, Katline::IPC::Message const &message) -> bool;
auto receive() -> Katline::IPC::Message;
auto exchange(u64 endpoint, Katline::IPC::Message request)
    -> Katline::IPC::Message;
auto map(Katline::Handle handle) -> Mapping;
auto allocate() -> Mapping;
auto valid(Packet const &packet) -> bool;
auto call(u64 endpoint, Operation operation, Packet &packet) -> Result<>;
auto reply(Katline::IPC::Message const &request, Result<> const &status)
    -> bool;
auto register_backend(u64 virtualfs, u64 backend, CL::StringView name) -> bool;
auto unregister_backend(u64 virtualfs, u64 backend, CL::StringView name)
    -> bool;
auto ready(u64 bootstrap, u64 tag, Result<> const &status = Result<>::Ok())
    -> void;
auto startup() -> Startup;
using Handler = Result<> (*)(Operation, Packet &, u64);
using DisconnectHandler = void (*)(u64);
[[noreturn]] auto serve(
    Handler handler, DisconnectHandler disconnected = nullptr) -> void;
auto dispatch(IFileSystem &filesystem, Operation operation, Packet &packet)
    -> Result<>;
[[noreturn]] auto serve(IFileSystem &filesystem, u64 virtualfs_endpoint)
    -> void;

struct RemoteFileSystem final : IFileSystem {
	explicit RemoteFileSystem(u64 endpoint)
	    : m_endpoint { endpoint }
	{
	}
	auto open(CL::StringView path, ObjectID &object, FileInfo &info)
	    -> Result<> override;
	auto close(ObjectID object) -> Result<> override;
	auto stat(ObjectID object, FileInfo &info) -> Result<> override;
	auto read(ObjectID object, u64 offset, CL::Span<u8> data,
	    usize &transferred) -> Result<> override;
	auto write(ObjectID object, u64 offset, CL::Span<u8 const> data,
	    usize &transferred) -> Result<> override;
	auto truncate(ObjectID object, u64 size) -> Result<> override;
	auto read_directory(ObjectID object, u64 index, DirectoryEntry &entry,
	    bool &found) -> Result<> override;
	auto create(CL::StringView path, Kind kind) -> Result<> override;
	auto remove(CL::StringView path, RemoveMode mode = RemoveMode::Any)
	    -> Result<> override;
	auto fallocate(ObjectID object, u64 offset, u64 length,
	    AllocationFlags flags) -> Result<> override;
	auto fsync(ObjectID object) -> Result<> override;
	auto rename(CL::StringView from, CL::StringView to) -> Result<> override;
	auto link(CL::StringView from, CL::StringView to) -> Result<> override;
	auto symlink(CL::StringView target, CL::StringView path)
	    -> Result<> override;
	auto readlink(ObjectID object, CL::Span<char> target, usize &size)
	    -> Result<> override;
	auto statfs(FileSystemInfo &info) -> Result<> override;
	auto sync() -> Result<> override;

private:
	u64 m_endpoint {};
};

struct Client {
	explicit Client(u64 endpoint)
	    : m_endpoint { endpoint }
	{
	}
	auto open(CL::StringView path, OpenMode mode, FileHandle &handle,
	    FileInfo &info, CL::StringView working_directory = {},
	    OpenFlags flags = {}) -> Result<>;
	auto close(FileHandle handle) -> Result<>;
	auto close_all() -> Result<>;
	auto stat(FileHandle handle, FileInfo &info) -> Result<>;
	auto read(FileHandle handle, CL::Span<u8> data, usize &transferred)
	    -> Result<>;
	auto write(FileHandle handle, CL::Span<u8 const> data, usize &transferred)
	    -> Result<>;
	auto seek(FileHandle handle, i64 displacement, SeekOrigin origin,
	    u64 &position) -> Result<>;
	auto truncate(FileHandle handle, u64 size) -> Result<>;
	auto read_directory(FileHandle handle, DirectoryEntry &entry, bool &found)
	    -> Result<>;
	auto create(CL::StringView path, Kind kind,
	    CL::StringView working_directory = {}) -> Result<>;
	auto remove(CL::StringView path, CL::StringView working_directory = {})
	    -> Result<>;
	auto pread(FileHandle handle, u64 offset, CL::Span<u8> data,
	    usize &transferred) -> Result<>;
	auto pwrite(FileHandle handle, u64 offset, CL::Span<u8 const> data,
	    usize &transferred) -> Result<>;
	auto fallocate(FileHandle handle, u64 offset, u64 length,
	    AllocationFlags flags = {}) -> Result<>;
	auto fsync(FileHandle handle) -> Result<>;
	auto fdatasync(FileHandle handle) -> Result<>;
	auto rewind_directory(FileHandle handle) -> Result<>;
	auto mkdir(CL::StringView path, CL::StringView working_directory = {})
	    -> Result<>;
	auto unlink(CL::StringView path, CL::StringView working_directory = {})
	    -> Result<>;
	auto rmdir(CL::StringView path, CL::StringView working_directory = {})
	    -> Result<>;
	auto rename(CL::StringView from, CL::StringView to,
	    CL::StringView working_directory = {}) -> Result<>;
	auto link(CL::StringView from, CL::StringView to,
	    CL::StringView working_directory = {}) -> Result<>;
	auto symlink(CL::StringView target, CL::StringView path,
	    CL::StringView working_directory = {}) -> Result<>;
	auto readlink(CL::StringView path, CL::Span<char> target, usize &size,
	    CL::StringView working_directory = {}) -> Result<>;
	auto stat(CL::StringView path, FileInfo &info,
	    CL::StringView working_directory = {}) -> Result<>;
	auto lstat(CL::StringView path, FileInfo &info,
	    CL::StringView working_directory = {}) -> Result<>;
	auto statfs(CL::StringView path, FileSystemInfo &info,
	    CL::StringView working_directory = {}) -> Result<>;
	auto sync(CL::StringView path, CL::StringView working_directory = {})
	    -> Result<>;

private:
	u64 m_endpoint {};
};
}

namespace {

Katline::IPC::Message g_deferred[256] {};
usize g_deferred_count {};
Katline::IPC::Message g_exits[256] {};
usize g_exit_count {};
u64 g_cookie_counter { 0x4653000000000000ull };

}

auto FS::send(u64 endpoint, Katline::IPC::Message const &message) -> bool
{
	for (usize attempt {}; attempt < 8; ++attempt) {
		auto const result { Katline::Syscalls::sys_ipc_send(
			endpoint, &message, 0) };

		if (result.is_ok())
			return true;

		if (!result.unwrap_err()
		        .template is<Katline::Syscalls::ErrorsV::QueueFull>())
			return false;
		Katline::Syscalls::sys_yield();
	}
	return false;
}

auto FS::receive() -> Katline::IPC::Message
{
	if (g_exit_count)
		return g_exits[--g_exit_count];
	Katline::IPC::Message notification {};
	if (Katline::Syscalls::sys_ipc_receive(&notification,
	        static_cast<u64>(Katline::IPC::ReceiveFlag::NotificationsOnly))
	        .is_ok())
		return notification;

	if (g_deferred_count) {
		auto const result { g_deferred[0] };

		for (usize i { 1 }; i < g_deferred_count; ++i)
			g_deferred[i - 1] = g_deferred[i];

		--g_deferred_count;

		return result;
	}

	for (;;) {
		Katline::IPC::Message message {};
		if (Katline::Syscalls::sys_ipc_receive(&message, 0).is_ok())
			return message;

		Katline::Syscalls::sys_yield();
	}
}

auto FS::exchange(u64 endpoint, Katline::IPC::Message request)
    -> Katline::IPC::Message
{
	request.cookie = ++g_cookie_counter;
	auto const unavailable { [] {
		Katline::IPC::Message failure {};
		failure.status = encode_status(Result<>::Err(StatusV::Unavailable {}));
		return failure;
	} };
	for (usize i {}; i < g_exit_count; ++i) {
		if (g_exits[i].args[0] == endpoint)
			return unavailable();
	}
	if (!send(endpoint, request))
		return unavailable();

	for (;;) {
		Katline::IPC::Message notification {};
		while (g_exit_count < sizeof(g_exits) / sizeof(g_exits[0])
		    && Katline::Syscalls::sys_ipc_receive(&notification,
		           static_cast<u64>(Katline::IPC::ReceiveFlag::NotificationsOnly)).is_ok()) {
			g_exits[g_exit_count++] = notification;
			if (notification.args[0] == endpoint)
				return unavailable();
		}
		Katline::IPC::Message message {};
		if (Katline::Syscalls::sys_ipc_receive(&message,
		        static_cast<u64>(Katline::IPC::ReceiveFlag::MessagesOnly))
		        .is_err()) {
			Katline::Syscalls::sys_yield();
			continue;
		}

		if (message.sender == endpoint && message.cookie == request.cookie
		    && message.type == request.type)
			return message;

		if (g_deferred_count < 256) {
			g_deferred[g_deferred_count++] = message;
		} else {
			reply(message, Result<>::Err(StatusV::Unavailable {}));
			for (auto handle : message.handles) {
				if (!handle.is_invalid())
					Katline::Syscalls::sys_handle_close(handle);
			}
		}
	}
}

auto FS::map(Katline::Handle handle) -> Mapping
{
	void *address {};
	auto const result { Katline::Syscalls::sys_memory_map(handle, 0,
		sizeof(Packet),
		Katline::MemoryMapFlags { Katline::MemoryMapFlag::Writable,
		    Katline::MemoryMapFlag::NoExecute },
		&address) };

	return { handle,
		result.is_ok() ? reinterpret_cast<Packet *>(*result) : nullptr };
}

auto FS::allocate() -> Mapping
{
	auto const result { Katline::Syscalls::sys_memory_create(sizeof(Packet)) };
	if (result.is_err())
		return {};

	auto mapping { map(*result) };

	if (mapping.packet)
		*mapping.packet = Packet {};

	return mapping;
}

auto FS::Mapping::close() -> void
{
	if (packet)
		Katline::Syscalls::sys_memory_unmap(packet, sizeof(Packet));
	if (!handle.is_invalid())
		Katline::Syscalls::sys_handle_close(handle);

	packet = nullptr;
	handle = {};
}

auto FS::valid(Packet const &packet) -> bool
{
	return packet.version == k_protocol_version
	    && packet.path_size <= k_path_capacity && packet.size <= k_data_capacity
	    && packet.working_directory_size <= k_path_capacity
	    && (packet.flags & ~1ull) == 0;
}

auto FS::call(u64 endpoint, Operation operation, Packet &packet) -> Result<>
{
	if (!valid(packet))
		return Result<>::Err(StatusV::InvalidRequest {});

	auto mapping { allocate() };
	if (!mapping.packet) {
		mapping.close();
		return Result<>::Err(StatusV::NoSpace {});
	}

	*mapping.packet = packet;
	auto const response { exchange(endpoint,
		Katline::IPC::make_request(operation)
		    .handle<0>(mapping.handle)
		    .build()) };

	for (auto handle : response.handles) {
		if (!handle.is_invalid())
			Katline::Syscalls::sys_handle_close(handle);
	}

	auto const result { *mapping.packet };
	mapping.close();

	if (!valid(result))
		return Result<>::Err(StatusV::InvalidRequest {});

	packet = result;

	return decode_status(response.status);
}

auto FS::encode_status(Result<> const &result) -> u64
{
	return result.is_ok() ? 0 : static_cast<u64>(result.unwrap_err().tag()) + 1;
}

auto FS::decode_status(u64 const code) -> Result<>
{
	if (code == 0)
		return Result<>::Ok();

	auto const last { Status { StatusV::NoData {} }.tag() };
	if (code > static_cast<u64>(last) + 1)
		return Result<>::Err(StatusV::InvalidRequest {});

	return Result<>::Err(Status::from_tag_unsafe(code - 1));
}

auto FS::reply(Katline::IPC::Message const &request, Result<> const &status)
    -> bool
{
	auto const message { Katline::IPC::make_reply(
		request, static_cast<Operation>(request.type), encode_status(status))
		    .build() };
	return Katline::Syscalls::sys_ipc_send(request.sender, &message, 0).is_ok();
}

auto FS::register_backend(u64 virtualfs, u64 backend, CL::StringView name)
    -> bool
{
	Packet packet {};
	if (name.size() > k_path_capacity)
		return false;
	packet.path_size = name.size();
	packet.offset = backend;
	for (usize i {}; i < name.size(); ++i)
		packet.path[i] = name.data()[i];
	return call(virtualfs, Operation::Register, packet).is_ok();
}

auto FS::unregister_backend(u64 virtualfs, u64 backend, CL::StringView name)
    -> bool
{
	Packet packet {};
	if (name.size() > k_path_capacity)
		return false;
	packet.path_size = name.size();
	packet.offset = backend;
	for (usize i {}; i < name.size(); ++i)
		packet.path[i] = name.data()[i];
	return call(virtualfs, Operation::Unregister, packet).is_ok();
}

auto FS::ready(u64 bootstrap, u64 tag, Result<> const &status) -> void
{
	Katline::Syscalls::sys_debug_u64(0x46530001, tag);
	Katline::IPC::Message message {};
	message.type = 0x102;
	message.args[0] = tag;
	message.status = encode_status(status);
	send(bootstrap, message);
}

auto FS::startup() -> Startup
{
	return *reinterpret_cast<Startup const *>(k_startup_address);
}

[[noreturn]] auto FS::serve(Handler handler, DisconnectHandler disconnected)
    -> void
{
	for (;;) {
		auto const request { receive() };
		if (request.type == k_service_shutdown) {
			for (auto handle : request.handles) {
				if (!handle.is_invalid())
					Katline::Syscalls::sys_handle_close(handle);
			}
			if (startup().process_manager_endpoint
			    && request.sender == startup().process_manager_endpoint)
				Katline::Syscalls::sys_exit(0);
			continue;
		}
		if (request.sender == 0
		    && request.type
		        == static_cast<u64>(
		            Katline::KernelNotificationType::ProcessExited)) {
			if (disconnected)
				disconnected(request.args[0]);
			continue;
		}
		auto mapping { map(request.handles[0]) };
		auto status { Result<>::Err(StatusV::InvalidRequest {}) };
		if (mapping.packet) {
			auto packet { *mapping.packet };

			if (valid(packet)) {
				status = handler(static_cast<Operation>(request.type), packet,
				    request.sender);
				*mapping.packet = packet;
			}
		}

		mapping.close();

		for (usize i { 1 }; i < 4; ++i) {
			if (!request.handles[i].is_invalid())
				Katline::Syscalls::sys_handle_close(request.handles[i]);
		}

		reply(request, status);
	}
}
