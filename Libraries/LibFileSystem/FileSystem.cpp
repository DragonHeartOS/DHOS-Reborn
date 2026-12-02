module LibFileSystem;

import CommonLib;

namespace {

FS::IFileSystem *g_filesystem {};
u64 g_virtualfs_endpoint {};

auto metadata(FS::Packet &packet, FS::FileInfo const info) -> void
{
	packet.file_size = info.size;
	packet.kind = info.kind;
	packet.read_only = info.read_only;
	packet.inode = info.inode;
	packet.links = info.links;
	packet.allocated_size = info.allocated_size;
}

auto valid_backend_path(CL::StringView const path) -> bool
{
	if (path.is_empty())
		return true;

	auto const parsed { FS::parse_path(path) };
	if (parsed.is_err() || parsed->absolute || parsed->trailing_separator)
		return false;

	usize pos {};
	while (pos < path.size()) {
		auto const start { pos };
		while (pos < path.size() && path.data()[pos] != '/')
			++pos;
		auto const component { CL::StringView {
			path.data() + start, pos - start } };
		if (component == CL::StringView { "." }
		    || component == CL::StringView { ".." })
			return false;
		if (pos < path.size())
			++pos;
	}
	return true;
}

auto handle(FS::Operation const operation, FS::Packet &packet, u64 const sender)
    -> FS::Result<>
{
	if (sender != g_virtualfs_endpoint)
		return FS::Result<>::Err(FS::StatusV::PermissionDenied {});

	return FS::dispatch(*g_filesystem, operation, packet);
}

}

auto FS::dispatch(IFileSystem &filesystem, Operation const operation,
    Packet &packet) -> Result<>
{
	if (!valid(packet))
		return Result<>::Err(StatusV::InvalidRequest {});

	ObjectID object { packet.object_id };
	FileInfo info {};
	packet.transferred = 0;
	auto const path { CL::StringView { packet.path, packet.path_size } };

	switch (operation) {
	case Operation::Sync:
		return filesystem.sync();
	case Operation::Statfs:
		return filesystem.statfs(packet.filesystem_info);
	case Operation::Open:
	case Operation::Create:
	case Operation::Remove:
	case Operation::Rename:
	case Operation::Link:
	case Operation::Symlink: {
		if (!valid_backend_path(path))
			return Result<>::Err(StatusV::InvalidPath {});

		if (operation == Operation::Create) {
			if (packet.kind != Kind::File && packet.kind != Kind::Directory)
				return Result<>::Err(StatusV::InvalidRequest {});
			return filesystem.create(path, packet.kind);
		}
		if (operation == Operation::Remove) {
			if (packet.remove_mode != RemoveMode::Any
			    && packet.remove_mode != RemoveMode::File
			    && packet.remove_mode != RemoveMode::Directory)
				return Result<>::Err(StatusV::InvalidRequest {});
			return filesystem.remove(path, packet.remove_mode);
		}
		if (operation != Operation::Open) {
			if (packet.size > k_path_capacity)
				return Result<>::Err(StatusV::InvalidPath {});
			auto const other { CL::StringView {
				reinterpret_cast<char const *>(packet.data),
				packet.size,
			} };
			if (operation == Operation::Symlink)
				return filesystem.symlink(other, path);
			if (!valid_backend_path(other))
				return Result<>::Err(StatusV::InvalidPath {});
			if (operation == Operation::Rename)
				return filesystem.rename(path, other);
			return filesystem.link(path, other);
		}

		auto const status { filesystem.open(path, object, info) };
		if (status.is_err())
			return status;
		if ((packet.flags & 1) && info.kind != Kind::Directory) {
			filesystem.close(object);
			return Result<>::Err(StatusV::NotDirectory {});
		}

		packet.object_id = object.value;
		metadata(packet, info);
		return Result<>::Ok();
	}
	default:
		break;
	}

	if (!object.value)
		return Result<>::Err(StatusV::InvalidHandle {});

	switch (operation) {
	case Operation::Close:
		return filesystem.close(object);
	case Operation::Stat: {
		auto const status { filesystem.stat(object, info) };
		if (status.is_ok())
			metadata(packet, info);
		return status;
	}
	case Operation::Read:
	case Operation::Write: {
		usize transferred {};
		auto status { Result<>::Ok() };
		if (operation == Operation::Read)
			status = filesystem.read(object, packet.offset,
			    CL::Span<u8> { packet.data, packet.size }, transferred);
		else
			status = filesystem.write(object, packet.offset,
			    CL::Span<u8 const> { packet.data, packet.size }, transferred);

		if (transferred > packet.size)
			return Result<>::Err(StatusV::InvalidRequest {});

		packet.size = transferred;
		packet.transferred = transferred;
		return status;
	}
	case Operation::Truncate:
		return filesystem.truncate(object, packet.offset);
	case Operation::Fallocate:
		return filesystem.fallocate(
		    object, packet.offset, packet.length, packet.allocation_flags);
	case Operation::Fsync:
		return filesystem.fsync(object);
	case Operation::Readlink: {
		usize size {};
		auto const status {
			filesystem.readlink(object,
			    CL::Span<char> {
			        reinterpret_cast<char *>(packet.data), packet.size },
			    size),
		};
		if (size > packet.size)
			return Result<>::Err(StatusV::InvalidRequest {});
		packet.size = size;
		return status;
	}
	case Operation::ReadDirectory: {
		DirectoryEntry entry {};
		bool found {};
		auto const status {
			filesystem.read_directory(object, packet.offset, entry, found),
		};
		if (status.is_err())
			return status;
		if (entry.name_size > k_path_capacity)
			return Result<>::Err(StatusV::InvalidRequest {});

		packet.size = found ? entry.name_size : 0;
		if (found) {
			metadata(packet, entry.info);
			for (usize i {}; i < entry.name_size; ++i)
				packet.data[i] = static_cast<u8>(entry.name[i]);
		}
		return Result<>::Ok();
	}
	default:
		return Result<>::Err(StatusV::Unsupported {});
	}
}

auto FS::seek(FileInfo const &info, u64 const current, i64 const displacement,
    SeekOrigin const origin, u64 &position) -> Result<>
{
	if (info.kind == Kind::Directory) {
		if (origin != SeekOrigin::Begin || displacement)
			return Result<>::Err(StatusV::InvalidOffset {});
		position = 0;
		return Result<>::Ok();
	}
	if (info.kind != Kind::File)
		return Result<>::Err(StatusV::InvalidRequest {});

	constexpr u64 k_max_position { 0x7fffffffffffffffull };
	u64 base {};
	switch (origin) {
	case SeekOrigin::Begin:
		break;
	case SeekOrigin::Current:
		base = current;
		break;
	case SeekOrigin::End:
		base = info.size;
		break;
	case SeekOrigin::Data:
	case SeekOrigin::Hole:
		if (displacement < 0 || static_cast<u64>(displacement) >= info.size)
			return Result<>::Err(StatusV::NoData {});
		position = origin == SeekOrigin::Data ? static_cast<u64>(displacement)
		                                      : info.size;
		return Result<>::Ok();
	default:
		return Result<>::Err(StatusV::InvalidRequest {});
	}

	if (base > k_max_position)
		return Result<>::Err(StatusV::InvalidOffset {});
	if (displacement < 0) {
		u64 const magnitude { static_cast<u64>(-(displacement + 1)) + 1 };
		if (magnitude > base)
			return Result<>::Err(StatusV::InvalidOffset {});
		position = base - magnitude;
	} else {
		u64 const magnitude { static_cast<u64>(displacement) };
		if (magnitude > k_max_position - base)
			return Result<>::Err(StatusV::InvalidOffset {});
		position = base + magnitude;
	}
	return Result<>::Ok();
}

[[noreturn]] auto FS::serve(
    IFileSystem &filesystem, u64 const virtualfs_endpoint) -> void
{
	g_filesystem = &filesystem;
	g_virtualfs_endpoint = virtualfs_endpoint;
	serve(handle);
}
