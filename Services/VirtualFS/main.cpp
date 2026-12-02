import CommonLib;
import LibKatline;
import LibFileSystem;

namespace {

constexpr usize k_max_open_files { 256 };
constexpr usize k_max_client_files { 64 };
constexpr u64 k_max_position { 0x7fffffffffffffffull };
constexpr usize k_max_symlinks { 40 };

struct Mount {
	u64 endpoint {};
	bool assignment {};
	usize name_size {};
	char name[FS::k_path_capacity] {};
	usize base_size {};
	char base[FS::k_path_capacity] {};
};

struct OpenFile {
	u64 id {};
	u64 owner {};
	u64 endpoint {};
	FS::ObjectID object {};
	u64 position {};
	FS::OpenMode mode {};
	FS::OpenFlags flags {};
};

struct Resolved {
	u64 endpoint {};
	usize size {};
	char path[FS::k_path_capacity] {};
	FS::FileInfo info {};
	bool exists {};
	bool root {};
	bool directory_required {};
};

enum class RequestTarget { Invalid, Path, Handle, Control };

struct OperationTraits {
	RequestTarget target {};
	bool follow {};
	bool missing {};
	bool mutation {};
};

constexpr auto operation_traits(FS::Operation const operation)
    -> OperationTraits
{
	using enum FS::Operation;
	switch (operation) {
	case Open:
	case Stat:
	case Assign:
	case Statfs:
	case Sync:
		return { .target = RequestTarget::Path, .follow = true };
	case Create:
	case Symlink:
		return {
			.target = RequestTarget::Path, .missing = true, .mutation = true
		};
	case Remove:
	case Rename:
		return { .target = RequestTarget::Path, .mutation = true };
	case Link:
	case Readlink:
		return { .target = RequestTarget::Path };
	case Close:
	case Seek:
	case Read:
	case Write:
	case ReadDirectory:
	case Truncate:
	case Fallocate:
	case Fsync:
		return { .target = RequestTarget::Handle };
	case Register:
	case Unregister:
	case SetMountManager:
	case CloseAll:
		return { .target = RequestTarget::Control };
	}
	return {};
}

Mount g_mounts[32] {};
OpenFile g_files[k_max_open_files] {};
u64 g_next_file_id { 1 };
u64 g_mount_manager {};

auto can_manage_mounts(u64 sender) -> bool
{
	if (g_mount_manager)
		return sender == g_mount_manager;
	auto const boot { FS::startup() };
	return sender == boot.loader_endpoint || sender == boot.bootstrap_endpoint;
}

auto lookup(CL::StringView name) -> Mount *
{
	for (auto &mount : g_mounts) {
		if (mount.endpoint
		    && CL::StringView { mount.name, mount.name_size } == name)
			return &mount;
	}
	return nullptr;
}

auto available() -> Mount *
{
	for (auto &mount : g_mounts) {
		if (!mount.endpoint)
			return &mount;
	}
	return nullptr;
}

auto append(char *buffer, usize &size, CL::StringView text) -> bool
{
	if (text.size() > FS::k_path_capacity - size)
		return false;
	for (usize i {}; i < text.size(); ++i)
		buffer[size++] = text.data()[i];
	return true;
}

auto pop_component(char *buffer, usize &size, usize root) -> bool
{
	if (size == root)
		return false;
	while (size > root && buffer[size - 1] != '/')
		--size;
	if (size > root)
		--size;
	return true;
}

auto special_final_component(CL::StringView path) -> bool
{
	auto const parsed { FS::parse_path(path) };
	if (!parsed.is_ok())
		return false;
	auto const components { parsed->components };
	usize end { components.size() };
	if (end && components.data()[end - 1] == '/')
		--end;
	usize start { end };
	while (start && components.data()[start - 1] != '/')
		--start;
	auto const final { CL::StringView {
		components.data() + start, end - start } };
	return final == CL::StringView { "." } || final == CL::StringView { ".." };
}

auto resolve(CL::StringView input, CL::StringView cwd, bool follow_final,
    bool allow_missing, Resolved &result) -> FS::Result<>
{
	result = {};
	auto const parsed { FS::parse_path(input) };
	if (!parsed.is_ok())
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});

	char pending[FS::k_path_capacity] {};
	usize pending_size {};
	if (!parsed->absolute) {
		auto const base { FS::parse_path(cwd) };
		if (!base.is_ok() || !base->absolute)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		if (!append(pending, pending_size, cwd))
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		if (pending_size && pending[pending_size - 1] != '/') {
			if (!append(pending, pending_size, CL::StringView { "/" }))
				return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		}
	}
	if (!append(pending, pending_size, input))
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});

	bool directory_required { parsed->trailing_separator };
	usize symlinks {};
	for (;;) {
		auto const full { FS::parse_path({ pending, pending_size }) };
		if (!full.is_ok() || !full->absolute)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		auto *mount { lookup(full->prefix) };
		if (!mount)
			return FS::Result<>::Err(FS::StatusV::NotFound {});

		FS::RemoteFileSystem filesystem { mount->endpoint };
		char visible[FS::k_path_capacity] {};
		usize visible_size {};
		append(visible, visible_size, full->prefix);
		append(visible, visible_size, CL::StringView { ":" });
		usize const visible_root { visible_size };
		result.endpoint = mount->endpoint;
		result.size = mount->base_size;
		for (usize i {}; i < mount->base_size; ++i)
			result.path[i] = mount->base[i];

		auto const components { full->components };
		usize pos {};
		FS::Kind current_kind { FS::Kind::Directory };
		bool restart {};
		while (pos < components.size()) {
			if (current_kind != FS::Kind::Directory)
				return FS::Result<>::Err(FS::StatusV::NotDirectory {});
			usize const start { pos };
			while (pos < components.size() && components.data()[pos] != '/')
				++pos;
			auto const component { CL::StringView {
				components.data() + start, pos - start } };
			if (pos < components.size())
				++pos;
			bool const last { pos == components.size() };
			if (component == CL::StringView { "." })
				continue;
			if (component == CL::StringView { ".." }) {
				if (!pop_component(visible, visible_size, visible_root)
				    || !pop_component(
				        result.path, result.size, mount->base_size))
					return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				continue;
			}

			if (result.size
			    && !append(result.path, result.size, CL::StringView { "/" }))
				return FS::Result<>::Err(FS::StatusV::InvalidPath {});
			if (!append(result.path, result.size, component))
				return FS::Result<>::Err(FS::StatusV::InvalidPath {});
			FS::ObjectID object {};
			FS::FileInfo info {};
			auto status { filesystem.open(
				{ result.path, result.size }, object, info) };
			if ((status.is_err()
			        && status.unwrap_err().is<FS::StatusV::NotFound>())
			    && last && allow_missing) {
				result.exists = false;
				result.root = false;
				result.directory_required = directory_required;
				return FS::Result<>::Ok();
			}
			if (status.is_err())
				return status;

			if (info.kind == FS::Kind::Symlink && (!last || follow_final)) {
				char target[FS::k_path_capacity] {};
				usize target_size {};
				status = filesystem.readlink(object,
				    CL::Span<char> { target, sizeof(target) }, target_size);
				auto const closed { filesystem.close(object) };
				if (status.is_err())
					return status;
				if (closed.is_err())
					return closed;
				if (++symlinks > k_max_symlinks)
					return FS::Result<>::Err(FS::StatusV::TooManySymlinks {});
				if (!target_size)
					return FS::Result<>::Err(FS::StatusV::NotFound {});

				char expanded[FS::k_path_capacity] {};
				usize expanded_size {};
				auto const target_path { FS::parse_path(
					{ target, target_size }) };
				if (target[0] == '/') {
					if (!append(
					        expanded, expanded_size, { visible, visible_root }))
						return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				} else if (!target_path.is_ok()) {
					return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				} else if (!target_path->absolute) {
					if (!append(
					        expanded, expanded_size, { visible, visible_size })
					    || !append(
					        expanded, expanded_size, CL::StringView { "/" }))
						return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				}
				if (!append(expanded, expanded_size, { target, target_size }))
					return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				if (!last) {
					if (expanded[expanded_size - 1] != '/'
					    && !append(
					        expanded, expanded_size, CL::StringView { "/" }))
						return FS::Result<>::Err(FS::StatusV::InvalidPath {});
					if (!append(expanded, expanded_size,
					        { components.data() + pos,
					            components.size() - pos }))
						return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				} else if (target[target_size - 1] == '/') {
					directory_required = true;
				}
				for (usize i {}; i < expanded_size; ++i)
					pending[i] = expanded[i];
				pending_size = expanded_size;
				restart = true;
				break;
			}

			status = filesystem.close(object);
			if (status.is_err())
				return status;
			current_kind = info.kind;
			if (!append(visible, visible_size, CL::StringView { "/" })
			    || !append(visible, visible_size, component))
				return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		}
		if (restart)
			continue;

		FS::ObjectID object {};
		auto status { filesystem.open(
			{ result.path, result.size }, object, result.info) };
		if (status.is_err())
			return status;
		status = filesystem.close(object);
		if (status.is_err())
			return status;
		if (directory_required && result.info.kind != FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		result.exists = true;
		result.root = visible_size == visible_root;
		result.directory_required = directory_required;
		return FS::Result<>::Ok();
	}
}

auto metadata(FS::Packet &packet, FS::FileInfo info) -> void
{
	packet.file_size = info.size;
	packet.kind = info.kind;
	packet.read_only = info.read_only;
	packet.inode = info.inode;
	packet.links = info.links;
	packet.allocated_size = info.allocated_size;
}

auto close_client(u64 sender, bool discard) -> FS::Result<>
{
	FS::Result<> result { FS::Result<>::Ok() };
	for (auto &file : g_files) {
		if (!file.id || file.owner != sender)
			continue;
		FS::RemoteFileSystem filesystem { file.endpoint };
		auto const status { filesystem.close(file.object) };
		if (status.is_ok() || discard)
			file = {};
		if (status.is_err() && result.is_ok())
			result = status;
	}
	return result;
}

auto watch_client(u64 sender, bool enabled) -> bool
{
	auto const response {
		FS::exchange(0,
		    Katline::IPC::make_request(enabled
		            ? Katline::KernelMessageType::WatchProcessExit
		            : Katline::KernelMessageType::UnwatchProcessExit)
		        .arg<0>(sender)
		        .build()),
	};
	return response.status == 0;
}

auto unwatch_closed_client(u64 sender) -> void
{
	for (auto const &mount : g_mounts) {
		if (mount.endpoint == sender)
			return;
	}
	for (auto const &file : g_files) {
		if (file.id && file.owner == sender)
			return;
	}
	watch_client(sender, false);
}

auto forget_backend(u64 endpoint, bool alive) -> void
{
	for (auto &mount : g_mounts) {
		if (mount.endpoint == endpoint)
			mount = {};
	}
	for (auto &file : g_files) {
		if (file.id && file.endpoint == endpoint) {
			auto const owner { file.owner };
			if (alive)
				FS::RemoteFileSystem { endpoint }.close(file.object);
			file = {};
			unwatch_closed_client(owner);
		}
	}
}

auto disconnected(u64 sender) -> void
{
	forget_backend(sender, false);
	close_client(sender, true);
	unwatch_closed_client(sender);
}

auto handle_file(FS::Operation operation, FS::Packet &packet, u64 sender)
    -> FS::Result<>
{
	OpenFile *file {};
	for (auto &entry : g_files) {
		if (entry.id && entry.id == packet.file_handle
		    && entry.owner == sender) {
			file = &entry;
			break;
		}
	}
	if (!file)
		return FS::Result<>::Err(FS::StatusV::InvalidHandle {});

	FS::RemoteFileSystem filesystem { file->endpoint };
	if (operation == FS::Operation::Close) {
		auto const status { filesystem.close(file->object) };
		if (status.is_ok()) {
			*file = {};
			unwatch_closed_client(sender);
		}
		return status;
	}
	if (operation == FS::Operation::Stat) {
		FS::FileInfo info {};
		auto const status { filesystem.stat(file->object, info) };
		if (status.is_ok())
			metadata(packet, info);
		return status;
	}
	if (operation == FS::Operation::Seek) {
		FS::FileInfo info {};
		auto const metadata_status { filesystem.stat(file->object, info) };
		if (metadata_status.is_err())
			return metadata_status;

		u64 position {};
		auto const status {
			FS::seek(info, file->position, packet.displacement, packet.origin,
			    position),
		};
		if (status.is_ok()) {
			file->position = position;
			packet.offset = position;
		}
		return status;
	}
	if (operation == FS::Operation::Fsync)
		return filesystem.fsync(file->object);

	bool const readable { (static_cast<u64>(file->mode) & 1) != 0 };
	bool const writable { (static_cast<u64>(file->mode) & 2) != 0 };
	if (operation == FS::Operation::ReadDirectory) {
		if (!readable)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		FS::DirectoryEntry entry {};
		bool found {};
		auto const status {
			filesystem.read_directory(
			    file->object, file->position, entry, found),
		};
		if (status.is_err())
			return status;
		packet.size = found ? entry.name_size : 0;
		if (found) {
			metadata(packet, entry.info);
			for (usize i {}; i < entry.name_size; ++i)
				packet.data[i] = static_cast<u8>(entry.name[i]);
			++file->position;
		}
		return FS::Result<>::Ok();
	}
	if (operation == FS::Operation::Truncate
	    || operation == FS::Operation::Fallocate) {
		if (!writable)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (operation == FS::Operation::Truncate)
			return filesystem.truncate(file->object, packet.offset);
		else
			return filesystem.fallocate(file->object, packet.offset,
			    packet.length, packet.allocation_flags);
	}

	bool const reading {
		operation == FS::Operation::Read,
	};
	bool const writing {
		operation == FS::Operation::Write,
	};
	bool const positioned {
		packet.positioned,
	};
	if (!reading && !writing)
		return FS::Result<>::Err(FS::StatusV::Unsupported {});
	if ((reading && !readable) || (writing && !writable))
		return FS::Result<>::Err(FS::StatusV::InvalidHandle {});

	u64 offset { positioned ? packet.offset : file->position };
	if (writing && packet.size && !positioned
	    && file->flags.contains(FS::OpenFlag::Append)) {
		FS::FileInfo info {};
		auto const status { filesystem.stat(file->object, info) };
		if (status.is_err())
			return status;
		offset = info.size;
	}
	if (offset > k_max_position || packet.size > k_max_position - offset)
		return FS::Result<>::Err(FS::StatusV::InvalidOffset {});

	usize transferred {};
	auto status { FS::Result<>::Ok() };
	if (reading)
		status = filesystem.read(file->object, offset,
		    CL::Span<u8> { packet.data, packet.size }, transferred);
	else
		status = filesystem.write(file->object, offset,
		    CL::Span<u8 const> { packet.data, packet.size }, transferred);
	if (!positioned && (status.is_ok() || transferred))
		file->position = offset + transferred;
	packet.offset = positioned ? offset + transferred : file->position;
	packet.size = transferred;
	packet.transferred = transferred;
	return status;
}

auto update_mount(FS::Packet &packet, u64 sender, bool remove) -> FS::Result<>
{
	if (!can_manage_mounts(sender) || !packet.offset || packet.offset == sender)
		return FS::Result<>::Err(FS::StatusV::PermissionDenied {});

	auto const parsed { FS::parse_path({ packet.path, packet.path_size }) };
	if (!parsed.is_ok() || !parsed->absolute || parsed->components.size())
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});
	auto *const existing { lookup(parsed->prefix) };
	if (remove) {
		if (!existing || existing->assignment || existing->endpoint != packet.offset)
			return FS::Result<>::Err(FS::StatusV::NotFound {});
		forget_backend(packet.offset, true);
		unwatch_closed_client(packet.offset);
		return FS::Result<>::Ok();
	}
	if (existing)
		return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
	for (auto const &mount : g_mounts) {
		if (mount.endpoint == packet.offset)
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
	}

	auto *mount { available() };
	if (!mount)
		return FS::Result<>::Err(FS::StatusV::NoSpace {});
	if (!watch_client(packet.offset, true))
		return FS::Result<>::Err(FS::StatusV::Unavailable {});

	mount->endpoint = packet.offset;
	mount->name_size = parsed->prefix.size();
	for (usize i {}; i < mount->name_size; ++i)
		mount->name[i] = parsed->prefix.data()[i];

	return FS::Result<>::Ok();
}

auto assign_mount(FS::Packet &packet, u64 sender, Resolved const &target)
    -> FS::Result<>
{
	if (!can_manage_mounts(sender))
		return FS::Result<>::Err(FS::StatusV::PermissionDenied {});

	if (target.info.kind != FS::Kind::Directory)
		return FS::Result<>::Err(FS::StatusV::NotDirectory {});
	if (!packet.size || packet.size >= FS::k_path_capacity)
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});

	auto const alias { FS::parse_path(
		{ reinterpret_cast<char const *>(packet.data), packet.size }) };
	if (!alias.is_ok() || !alias->absolute || alias->components.size())
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});

	auto *mount { lookup(alias->prefix) };
	if (mount && !mount->assignment)
		return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
	if (!mount)
		mount = available();
	if (!mount)
		return FS::Result<>::Err(FS::StatusV::NoSpace {});

	*mount = {};
	mount->assignment = true;
	mount->endpoint = target.endpoint;
	mount->name_size = alias->prefix.size();
	mount->base_size = target.size;
	for (usize i {}; i < mount->name_size; ++i)
		mount->name[i] = alias->prefix.data()[i];

	for (usize i {}; i < mount->base_size; ++i)
		mount->base[i] = target.path[i];

	return FS::Result<>::Ok();
}

auto open_file(FS::Packet &packet, u64 sender, Resolved const &target)
    -> FS::Result<>
{
	if (packet.mode != FS::OpenMode::Read && packet.mode != FS::OpenMode::Write
	    && packet.mode != FS::OpenMode::ReadWrite)
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
	if (packet.open_flags.raw() & ~u64 { 63 })
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
	bool const writable { (static_cast<u64>(packet.mode) & 2) != 0 };
	if (packet.open_flags.contains(FS::OpenFlag::Truncate) && !writable)
		return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
	if (target.exists && packet.open_flags.contains(FS::OpenFlag::Create)
	    && packet.open_flags.contains(FS::OpenFlag::Exclusive))
		return FS::Result<>::Err(FS::StatusV::AlreadyExists {});

	OpenFile *slot {};
	usize count {};
	for (auto &file : g_files) {
		if (!file.id && !slot)
			slot = &file;
		if (file.id && file.owner == sender)
			++count;
	}
	if (!slot || count >= k_max_client_files || !g_next_file_id)
		return FS::Result<>::Err(FS::StatusV::NoSpace {});

	FS::RemoteFileSystem filesystem { target.endpoint };
	if (!target.exists) {
		if (!packet.open_flags.contains(FS::OpenFlag::Create))
			return FS::Result<>::Err(FS::StatusV::NotFound {});
		if (packet.open_flags.contains(FS::OpenFlag::Directory))
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if (target.directory_required || (packet.flags & 1))
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		auto const status { filesystem.create(
			{ target.path, target.size }, FS::Kind::File) };
		if (status.is_err())
			return status;
	}

	FS::ObjectID object {};
	FS::FileInfo info {};
	auto status { filesystem.open({ target.path, target.size }, object, info) };
	if (status.is_err())
		return status;
	if (info.kind == FS::Kind::Symlink)
		status = FS::Result<>::Err(FS::StatusV::TooManySymlinks {});
	else if (((packet.flags & 1)
	             || packet.open_flags.contains(FS::OpenFlag::Directory))
	    && info.kind != FS::Kind::Directory)
		status = FS::Result<>::Err(FS::StatusV::NotDirectory {});
	else if (writable && info.kind == FS::Kind::Directory)
		status = FS::Result<>::Err(FS::StatusV::IsDirectory {});
	else if (writable && info.read_only)
		status = FS::Result<>::Err(FS::StatusV::ReadOnly {});
	else if (packet.open_flags.contains(FS::OpenFlag::Truncate)) {
		status = filesystem.truncate(object, 0);
		if (status.is_ok())
			status = filesystem.stat(object, info);
	}
	if (status.is_err()) {
		filesystem.close(object);
		return status;
	}
	if (!count && !watch_client(sender, true)) {
		filesystem.close(object);
		return FS::Result<>::Err(FS::StatusV::Unavailable {});
	}

	*slot = { g_next_file_id++, sender, target.endpoint, object, 0, packet.mode,
		packet.open_flags };
	packet.file_handle = slot->id;
	packet.offset = 0;
	metadata(packet, info);
	return FS::Result<>::Ok();
}

auto handle(FS::Operation operation, FS::Packet &packet, u64 sender)
    -> FS::Result<>
{
	packet.object_id = 0;
	packet.transferred = 0;
	if (operation == FS::Operation::SetMountManager) {
		if (g_mount_manager || !can_manage_mounts(sender) || !packet.offset)
			return FS::Result<>::Err(FS::StatusV::PermissionDenied {});
		g_mount_manager = packet.offset;
		return FS::Result<>::Ok();
	}
	if (operation == FS::Operation::Register || operation == FS::Operation::Unregister)
		return update_mount(packet, sender, operation == FS::Operation::Unregister);
	if (operation == FS::Operation::Assign && !can_manage_mounts(sender))
		return FS::Result<>::Err(FS::StatusV::PermissionDenied {});
	if (operation == FS::Operation::CloseAll) {
		auto const status { close_client(sender, false) };
		unwatch_closed_client(sender);
		return status;
	}
	auto const traits { operation_traits(operation) };
	if (traits.target == RequestTarget::Invalid)
		return FS::Result<>::Err(FS::StatusV::Unsupported {});
	if (packet.file_handle || traits.target == RequestTarget::Handle)
		return handle_file(operation, packet, sender);

	bool follow { traits.follow };
	if (packet.open_flags.contains(FS::OpenFlag::NoFollow)
	    || (operation == FS::Operation::Open
	        && packet.open_flags.contains(FS::OpenFlag::Create)
	        && packet.open_flags.contains(FS::OpenFlag::Exclusive)))
		follow = false;
	bool const missing {
		traits.missing
		    || (operation == FS::Operation::Open
		        && packet.open_flags.contains(FS::OpenFlag::Create)),
	};
	if (traits.mutation
	    && special_final_component({ packet.path, packet.path_size }))
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});
	Resolved target {};
	auto const cwd { CL::StringView {
		packet.working_directory, packet.working_directory_size } };
	auto status { resolve(
		{ packet.path, packet.path_size }, cwd, follow, missing, target) };
	if (status.is_err())
		return status;
	if ((packet.flags & 1) && target.exists
	    && target.info.kind != FS::Kind::Directory)
		return FS::Result<>::Err(FS::StatusV::NotDirectory {});
	if (operation == FS::Operation::Open)
		return open_file(packet, sender, target);
	if (operation == FS::Operation::Assign)
		return assign_mount(packet, sender, target);

	FS::RemoteFileSystem filesystem { target.endpoint };
	auto const path { CL::StringView { target.path, target.size } };
	if (operation == FS::Operation::Stat) {
		metadata(packet, target.info);
		return FS::Result<>::Ok();
	}
	if (operation == FS::Operation::Statfs)
		return filesystem.statfs(packet.filesystem_info);
	if (operation == FS::Operation::Sync)
		return filesystem.sync();
	if (operation == FS::Operation::Create) {
		if (packet.kind != FS::Kind::File && packet.kind != FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if (target.exists)
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
		if (packet.kind == FS::Kind::File && target.directory_required)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		return filesystem.create(path, packet.kind);
	}
	if (operation == FS::Operation::Readlink) {
		FS::ObjectID object {};
		FS::FileInfo info {};
		status = filesystem.open(path, object, info);
		if (status.is_err())
			return status;
		usize size {};
		status = filesystem.readlink(object,
		    CL::Span<char> {
		        reinterpret_cast<char *>(packet.data), packet.size },
		    size);
		auto const closed { filesystem.close(object) };
		packet.size = size;
		return status.is_ok() ? closed : status;
	}
	if (operation == FS::Operation::Symlink) {
		if (target.exists)
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
		if (target.directory_required)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		if (!packet.size || packet.size > FS::k_path_capacity)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		auto const value { CL::StringView {
			reinterpret_cast<char const *>(packet.data), packet.size } };
		auto link_path { value };
		if (value.data()[0] == '/') {
			if (value.size() == 1)
				return filesystem.symlink(value, path);
			link_path = { value.data() + 1, value.size() - 1 };
		}
		if (!FS::parse_path(link_path).is_ok())
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		return filesystem.symlink(value, path);
	}
	if (operation == FS::Operation::Rename
	    || operation == FS::Operation::Link) {
		if (target.root || !packet.size || packet.size > FS::k_path_capacity)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		if (special_final_component(
		        { reinterpret_cast<char const *>(packet.data), packet.size }))
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		Resolved destination {};
		status = resolve(
		    { reinterpret_cast<char const *>(packet.data), packet.size }, cwd,
		    false, true, destination);
		if (status.is_err())
			return status;
		if (destination.endpoint != target.endpoint)
			return FS::Result<>::Err(FS::StatusV::CrossDevice {});
		if (destination.root)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		if (destination.directory_required && !destination.exists)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		auto const other { CL::StringView {
			destination.path, destination.size } };
		return operation == FS::Operation::Rename
		    ? filesystem.rename(path, other)
		    : filesystem.link(path, other);
	}
	if (target.root)
		return FS::Result<>::Err(FS::StatusV::InvalidPath {});
	if (operation == FS::Operation::Remove)
		return filesystem.remove(path, packet.remove_mode);
	return FS::Result<>::Err(FS::StatusV::Unsupported {});
}

}

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	FS::ready(FS::startup().bootstrap_endpoint, 1);
	FS::serve(handle, disconnected);
}
