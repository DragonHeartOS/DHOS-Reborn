module LibFileSystem;

import CommonLib;

namespace {

auto set_path(FS::Packet &packet, CL::StringView path, CL::StringView cwd)
    -> bool
{
	if (path.size() > FS::k_path_capacity || cwd.size() > FS::k_path_capacity)
		return false;

	for (usize i {}; i < path.size(); ++i)
		packet.path[i] = path.data()[i];
	for (usize i {}; i < cwd.size(); ++i)
		packet.working_directory[i] = cwd.data()[i];
	packet.path_size = path.size();
	packet.working_directory_size = cwd.size();
	return true;
}

auto path_call(u64 endpoint, FS::Operation operation, CL::StringView path,
    CL::StringView cwd, CL::StringView other,
    FS::RemoveMode mode = FS::RemoveMode::Any) -> FS::Result<>
{
	FS::Packet packet {};
	if (!set_path(packet, path, cwd) || other.size() > FS::k_path_capacity)
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});
	packet.size = other.size();
	packet.remove_mode = mode;
	for (usize i {}; i < other.size(); ++i)
		packet.data[i] = static_cast<u8>(other.data()[i]);
	return FS::call(endpoint, operation, packet);
}

template<typename ID>
auto object_call(u64 endpoint, FS::Operation operation, ID id) -> FS::Result<>
{
	FS::Packet packet {};
	if constexpr (CL::IsSameV<ID, FS::ObjectID>)
		packet.object_id = id.value;
	else
		packet.file_handle = id.value;
	return FS::call(endpoint, operation, packet);
}

template<typename ID>
auto allocation(u64 endpoint, ID id, u64 offset, u64 length,
    FS::AllocationFlags flags) -> FS::Result<>
{
	FS::Packet packet {};
	if constexpr (CL::IsSameV<ID, FS::ObjectID>)
		packet.object_id = id.value;
	else
		packet.file_handle = id.value;
	packet.offset = offset;
	packet.length = length;
	packet.allocation_flags = flags;
	return FS::call(endpoint, FS::Operation::Fallocate, packet);
}

auto copy_link(FS::Packet const &packet, CL::Span<char> target, usize &size)
    -> FS::Result<>
{
	if (packet.size > target.size() || packet.size > FS::k_path_capacity)
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
	size = packet.size;
	for (usize i {}; i < size; ++i)
		target[i] = static_cast<char>(packet.data[i]);
	return FS::Result<>::Ok();
}

auto path_stat(u64 endpoint, FS::Operation operation, CL::StringView path,
    FS::FileInfo &info, CL::StringView cwd, FS::OpenFlags flags = {})
    -> FS::Result<>
{
	FS::Packet packet {};
	if (!set_path(packet, path, cwd))
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});
	packet.open_flags = flags;
	auto const status { FS::call(endpoint, operation, packet) };
	if (status.is_ok())
		info = { packet.file_size, packet.kind, packet.read_only, packet.inode,
			packet.links, packet.allocated_size };
	return status;
}

template<typename Byte>
auto positioned_io(u64 endpoint, FS::Operation operation, FS::FileHandle handle,
    u64 offset, CL::Span<Byte> data, usize &transferred) -> FS::Result<>
{
	transferred = 0;
	constexpr u64 k_max_position { 0x7fffffffffffffffull };
	if (offset > k_max_position || data.size() > k_max_position - offset)
		return FS::Result<>::Err(FS::StatusV::InvalidOffset {});

	do {
		usize count { data.size() - transferred };
		if (count > FS::k_data_capacity)
			count = FS::k_data_capacity;
		FS::Packet packet {};
		packet.file_handle = handle.value;
		packet.offset = offset + transferred;
		packet.size = count;
		packet.positioned = true;
		if constexpr (CL::IsSameV<Byte, u8 const>) {
			for (usize i {}; i < count; ++i)
				packet.data[i] = data[transferred + i];
		}

		auto const status { FS::call(endpoint, operation, packet) };
		if (packet.transferred > count)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if constexpr (CL::IsSameV<Byte, u8>) {
			for (usize i {}; i < packet.transferred; ++i)
				data[transferred + i] = packet.data[i];
		}
		transferred += packet.transferred;
		if (status.is_err())
			return status;
		if (packet.transferred < count || !count)
			break;
	} while (transferred < data.size());

	return FS::Result<>::Ok();
}

}

auto FS::RemoteFileSystem::fallocate(
    ObjectID object, u64 offset, u64 length, AllocationFlags flags) -> Result<>
{
	return allocation(m_endpoint, object, offset, length, flags);
}

auto FS::RemoteFileSystem::fsync(ObjectID object) -> Result<>
{
	return object_call(m_endpoint, Operation::Fsync, object);
}

auto FS::RemoteFileSystem::rename(CL::StringView from, CL::StringView to)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Rename, from, {}, to);
}

auto FS::RemoteFileSystem::link(CL::StringView from, CL::StringView to)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Link, from, {}, to);
}

auto FS::RemoteFileSystem::symlink(CL::StringView target, CL::StringView path)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Symlink, path, {}, target);
}

auto FS::RemoteFileSystem::readlink(
    ObjectID object, CL::Span<char> target, usize &size) -> Result<>
{
	size = 0;
	Packet packet {};
	packet.object_id = object.value;
	packet.size
	    = target.size() < k_path_capacity ? target.size() : k_path_capacity;
	if (!packet.size)
		return Result<>::Err(StatusV::InvalidRequest {});
	auto const status { call(m_endpoint, Operation::Readlink, packet) };
	return status.is_ok() ? copy_link(packet, target, size) : status;
}

auto FS::RemoteFileSystem::statfs(FileSystemInfo &info) -> Result<>
{
	Packet packet {};
	auto const status { call(m_endpoint, Operation::Statfs, packet) };
	if (status.is_ok())
		info = packet.filesystem_info;
	return status;
}

auto FS::RemoteFileSystem::sync() -> Result<>
{
	Packet packet {};
	return call(m_endpoint, Operation::Sync, packet);
}

auto FS::Client::pread(FileHandle handle, u64 offset, CL::Span<u8> data,
    usize &transferred) -> Result<>
{
	return positioned_io(
	    m_endpoint, Operation::Read, handle, offset, data, transferred);
}

auto FS::Client::pwrite(FileHandle handle, u64 offset, CL::Span<u8 const> data,
    usize &transferred) -> Result<>
{
	return positioned_io(
	    m_endpoint, Operation::Write, handle, offset, data, transferred);
}

auto FS::Client::fallocate(FileHandle handle, u64 offset, u64 length,
    AllocationFlags flags) -> Result<>
{
	return allocation(m_endpoint, handle, offset, length, flags);
}

auto FS::Client::fsync(FileHandle handle) -> Result<>
{
	return object_call(m_endpoint, Operation::Fsync, handle);
}

auto FS::Client::fdatasync(FileHandle handle) -> Result<>
{
	return fsync(handle);
}

auto FS::Client::rewind_directory(FileHandle handle) -> Result<>
{
	FileInfo info {};
	auto const status { stat(handle, info) };
	if (status.is_err())
		return status;
	if (info.kind != Kind::Directory)
		return Result<>::Err(StatusV::NotDirectory {});

	u64 position {};
	return seek(handle, 0, SeekOrigin::Begin, position);
}

auto FS::Client::mkdir(CL::StringView path, CL::StringView working_directory)
    -> Result<>
{
	return create(path, Kind::Directory, working_directory);
}

auto FS::Client::unlink(CL::StringView path, CL::StringView working_directory)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Remove, path, working_directory, {},
	    RemoveMode::File);
}

auto FS::Client::rmdir(CL::StringView path, CL::StringView working_directory)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Remove, path, working_directory, {},
	    RemoveMode::Directory);
}

auto FS::Client::rename(CL::StringView from, CL::StringView to,
    CL::StringView working_directory) -> Result<>
{
	return path_call(
	    m_endpoint, Operation::Rename, from, working_directory, to);
}

auto FS::Client::link(CL::StringView from, CL::StringView to,
    CL::StringView working_directory) -> Result<>
{
	return path_call(m_endpoint, Operation::Link, from, working_directory, to);
}

auto FS::Client::symlink(CL::StringView target, CL::StringView path,
    CL::StringView working_directory) -> Result<>
{
	return path_call(
	    m_endpoint, Operation::Symlink, path, working_directory, target);
}

auto FS::Client::readlink(CL::StringView path, CL::Span<char> target,
    usize &size, CL::StringView working_directory) -> Result<>
{
	size = 0;
	Packet packet {};
	if (!set_path(packet, path, working_directory))
		return Result<>::Err(StatusV::InvalidPath {});
	packet.size
	    = target.size() < k_path_capacity ? target.size() : k_path_capacity;
	if (!packet.size)
		return Result<>::Err(StatusV::InvalidRequest {});
	auto const status { call(m_endpoint, Operation::Readlink, packet) };
	return status.is_ok() ? copy_link(packet, target, size) : status;
}

auto FS::Client::stat(CL::StringView path, FileInfo &info,
    CL::StringView working_directory) -> Result<>
{
	return path_stat(
	    m_endpoint, Operation::Stat, path, info, working_directory);
}

auto FS::Client::lstat(CL::StringView path, FileInfo &info,
    CL::StringView working_directory) -> Result<>
{
	return path_stat(m_endpoint, Operation::Stat, path, info, working_directory,
	    OpenFlags { OpenFlag::NoFollow });
}

auto FS::Client::statfs(CL::StringView path, FileSystemInfo &info,
    CL::StringView working_directory) -> Result<>
{
	Packet packet {};
	if (!set_path(packet, path, working_directory))
		return Result<>::Err(StatusV::InvalidPath {});
	auto const status { call(m_endpoint, Operation::Statfs, packet) };
	if (status.is_ok())
		info = packet.filesystem_info;
	return status;
}

auto FS::Client::sync(CL::StringView path, CL::StringView working_directory)
    -> Result<>
{
	return path_call(m_endpoint, Operation::Sync, path, working_directory, {});
}
