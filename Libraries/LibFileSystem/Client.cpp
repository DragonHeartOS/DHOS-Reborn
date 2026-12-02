module LibFileSystem;

import CommonLib;

namespace {

inline constexpr auto metadata(FS::Packet const &packet) -> FS::FileInfo
{
	return {
		packet.file_size,
		packet.kind,
		packet.read_only,
		packet.inode,
		packet.links,
		packet.allocated_size,
	};
}

auto path_packet(FS::Packet &packet, CL::StringView path,
    CL::StringView working_directory = {}) -> bool
{
	if (path.size() > FS::k_path_capacity
	    || working_directory.size() > FS::k_path_capacity)
		return false;

	packet.path_size = path.size();
	packet.working_directory_size = working_directory.size();
	for (usize i {}; i < path.size(); ++i)
		packet.path[i] = path.data()[i];
	for (usize i {}; i < working_directory.size(); ++i)
		packet.working_directory[i] = working_directory.data()[i];

	return true;
}

auto directory_result(FS::Packet const &packet, FS::DirectoryEntry &entry,
    bool &found) -> FS::Result<>
{
	if (packet.size > FS::k_path_capacity)
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});

	found = packet.size != 0;
	entry = {};
	if (found) {
		entry.info = metadata(packet);
		entry.name_size = packet.size;
		for (usize i {}; i < entry.name_size; ++i)
			entry.name[i] = static_cast<char>(packet.data[i]);
	}

	return FS::Result<>::Ok();
}

template<typename Byte>
auto transfer(u64 const endpoint, FS::Operation const operation,
    FS::Packet &packet, CL::Span<Byte> data, usize &transferred) -> FS::Result<>
{
	transferred = 0;
	if (data.size() > FS::k_data_capacity)
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});

	packet.size = data.size();
	if constexpr (CL::IsSameV<Byte, u8 const>) {
		for (usize i {}; i < data.size(); ++i)
			packet.data[i] = data[i];
	}

	auto const status { FS::call(endpoint, operation, packet) };
	if (packet.transferred > data.size())
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});

	transferred = packet.transferred;
	if constexpr (CL::IsSameV<Byte, u8>) {
		for (usize i {}; i < transferred; ++i)
			data[i] = packet.data[i];
	}

	return status;
}

}

auto FS::RemoteFileSystem::open(
    CL::StringView path, ObjectID &object, FileInfo &info) -> Result<>
{
	Packet packet {};
	if (!path_packet(packet, path))
		return Result<>::Err(StatusV::InvalidPath {});

	auto const status { call(m_endpoint, Operation::Open, packet) };
	if (status.is_ok()) {
		if (!packet.object_id)
			return Result<>::Err(StatusV::InvalidHandle {});
		object.value = packet.object_id;
		info = metadata(packet);
	}

	return status;
}

auto FS::RemoteFileSystem::close(ObjectID object) -> Result<>
{
	Packet packet {};
	packet.object_id = object.value;
	return call(m_endpoint, Operation::Close, packet);
}

auto FS::RemoteFileSystem::stat(ObjectID object, FileInfo &info) -> Result<>
{
	Packet packet {};
	packet.object_id = object.value;
	auto const status { call(m_endpoint, Operation::Stat, packet) };
	if (status.is_ok())
		info = metadata(packet);
	return status;
}

auto FS::RemoteFileSystem::read(ObjectID object, u64 offset, CL::Span<u8> data,
    usize &transferred) -> Result<>
{
	Packet packet {};
	packet.object_id = object.value;
	packet.offset = offset;
	return transfer(m_endpoint, Operation::Read, packet, data, transferred);
}

auto FS::RemoteFileSystem::write(ObjectID object, u64 offset,
    CL::Span<u8 const> data, usize &transferred) -> Result<>
{
	Packet packet {};
	packet.object_id = object.value;
	packet.offset = offset;
	return transfer(m_endpoint, Operation::Write, packet, data, transferred);
}

auto FS::RemoteFileSystem::truncate(ObjectID object, u64 size) -> Result<>
{
	Packet packet {};
	packet.object_id = object.value;
	packet.offset = size;
	return call(m_endpoint, Operation::Truncate, packet);
}

auto FS::RemoteFileSystem::read_directory(
    ObjectID object, u64 index, DirectoryEntry &entry, bool &found) -> Result<>
{
	found = false;
	Packet packet {};
	packet.object_id = object.value;
	packet.offset = index;
	auto const status { call(m_endpoint, Operation::ReadDirectory, packet) };
	return status.is_ok() ? directory_result(packet, entry, found) : status;
}

auto FS::RemoteFileSystem::create(CL::StringView path, Kind kind) -> Result<>
{
	if (kind != Kind::File && kind != Kind::Directory)
		return Result<>::Err(StatusV::InvalidRequest {});
	Packet packet {};
	if (!path_packet(packet, path))
		return Result<>::Err(StatusV::InvalidPath {});
	packet.kind = kind;
	return call(m_endpoint, Operation::Create, packet);
}

auto FS::RemoteFileSystem::remove(CL::StringView path, RemoveMode const mode)
    -> Result<>
{
	Packet packet {};
	if (!path_packet(packet, path))
		return Result<>::Err(StatusV::InvalidPath {});
	packet.remove_mode = mode;
	return call(m_endpoint, Operation::Remove, packet);
}

auto FS::Client::open(CL::StringView path, OpenMode mode, FileHandle &handle,
    FileInfo &info, CL::StringView working_directory, OpenFlags flags)
    -> Result<>
{
	Packet packet {};
	if (!path_packet(packet, path, working_directory))
		return Result<>::Err(StatusV::InvalidPath {});
	packet.mode = mode;
	packet.open_flags = flags;
	auto const status { call(m_endpoint, Operation::Open, packet) };
	if (status.is_ok()) {
		if (!packet.file_handle)
			return Result<>::Err(StatusV::InvalidHandle {});
		handle.value = packet.file_handle;
		info = metadata(packet);
	}
	return status;
}

auto FS::Client::close(FileHandle handle) -> Result<>
{
	Packet packet {};
	packet.file_handle = handle.value;
	return call(m_endpoint, Operation::Close, packet);
}

auto FS::Client::close_all() -> Result<>
{
	Packet packet {};
	return call(m_endpoint, Operation::CloseAll, packet);
}

auto FS::Client::stat(FileHandle handle, FileInfo &info) -> Result<>
{
	Packet packet {};
	packet.file_handle = handle.value;
	auto const status { call(m_endpoint, Operation::Stat, packet) };
	if (status.is_ok())
		info = metadata(packet);
	return status;
}

auto FS::Client::read(FileHandle handle, CL::Span<u8> data, usize &transferred)
    -> Result<>
{
	transferred = 0;
	if (data.empty()) {
		Packet packet {};
		packet.file_handle = handle.value;
		return transfer(m_endpoint, Operation::Read, packet, data, transferred);
	}

	while (transferred < data.size()) {
		usize count { data.size() - transferred };
		if (count > k_data_capacity)
			count = k_data_capacity;

		Packet packet {};
		packet.file_handle = handle.value;
		usize done {};
		auto const status {
			transfer(m_endpoint, Operation::Read, packet,
			    CL::Span<u8> { data.data() + transferred, count }, done),
		};
		transferred += done;
		if (status.is_err())
			return status;
		if (done < count)
			break;
	}
	return Result<>::Ok();
}

auto FS::Client::write(
    FileHandle handle, CL::Span<u8 const> data, usize &transferred) -> Result<>
{
	transferred = 0;
	if (data.empty()) {
		Packet packet {};
		packet.file_handle = handle.value;
		return transfer(
		    m_endpoint, Operation::Write, packet, data, transferred);
	}

	while (transferred < data.size()) {
		usize count { data.size() - transferred };
		if (count > k_data_capacity)
			count = k_data_capacity;

		Packet packet {};
		packet.file_handle = handle.value;
		usize done {};
		auto const status {
			transfer(m_endpoint, Operation::Write, packet,
			    CL::Span<u8 const> { data.data() + transferred, count }, done),
		};
		transferred += done;
		if (status.is_err())
			return status;
		if (done < count)
			break;
	}
	return Result<>::Ok();
}

auto FS::Client::seek(FileHandle handle, i64 displacement, SeekOrigin origin,
    u64 &position) -> Result<>
{
	Packet packet {};
	packet.file_handle = handle.value;
	packet.displacement = displacement;
	packet.origin = origin;
	auto const status { call(m_endpoint, Operation::Seek, packet) };
	if (status.is_ok())
		position = packet.offset;
	return status;
}

auto FS::Client::truncate(FileHandle handle, u64 size) -> Result<>
{
	Packet packet {};
	packet.file_handle = handle.value;
	packet.offset = size;
	return call(m_endpoint, Operation::Truncate, packet);
}

auto FS::Client::read_directory(
    FileHandle handle, DirectoryEntry &entry, bool &found) -> Result<>
{
	found = false;
	Packet packet {};
	packet.file_handle = handle.value;
	auto const status { call(m_endpoint, Operation::ReadDirectory, packet) };
	return status.is_ok() ? directory_result(packet, entry, found) : status;
}

auto FS::Client::create(CL::StringView path, Kind kind,
    CL::StringView working_directory) -> Result<>
{
	if (kind != Kind::File && kind != Kind::Directory)
		return Result<>::Err(StatusV::InvalidRequest {});
	Packet packet {};
	if (!path_packet(packet, path, working_directory))
		return Result<>::Err(StatusV::InvalidPath {});
	packet.kind = kind;
	return call(m_endpoint, Operation::Create, packet);
}

auto FS::Client::remove(CL::StringView path, CL::StringView working_directory)
    -> Result<>
{
	Packet packet {};
	if (!path_packet(packet, path, working_directory))
		return Result<>::Err(StatusV::InvalidPath {});
	return call(m_endpoint, Operation::Remove, packet);
}
