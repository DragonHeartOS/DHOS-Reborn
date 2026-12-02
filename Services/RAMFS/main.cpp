import CommonLib;
import LibKatline;
import LibFileSystem;

namespace {

constexpr usize k_max_nodes { 256 };
constexpr usize k_max_file_size { 1024 * 1024 };
constexpr usize k_memory_limit { 16 * 1024 * 1024 };
constexpr usize k_max_entries { 512 };
constexpr usize k_max_name_size { 255 };

struct Node {
	bool active {};
	usize links {};
	u64 id {};
	usize references {};
	FS::Kind kind {};
	usize parent {};
	Katline::Handle memory {};
	u8 *data {};
	usize capacity {};
	usize size {};
};

struct Entry {
	bool active {};
	usize parent {};
	usize node {};
	usize name_size {};
	char name[k_max_name_size] {};
};

struct RAMFS final : FS::IFileSystem {
	constexpr RAMFS()
	{
		m_nodes[0].active = true;
		m_nodes[0].links = 2;
		m_nodes[0].id = 1;
		m_nodes[0].kind = FS::Kind::Directory;
	}

	auto open(CL::StringView path, FS::ObjectID &object, FS::FileInfo &info)
	    -> FS::Result<> override
	{
		usize index {};
		auto const status { lookup(path, index) };
		if (status.is_err())
			return status;

		auto &node { m_nodes[index] };
		++node.references;
		object.value = node.id;
		info = metadata(node);
		return FS::Result<>::Ok();
	}

	auto close(FS::ObjectID object) -> FS::Result<> override
	{
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});

		--node->references;
		collect(*node);

		return FS::Result<>::Ok();
	}

	auto stat(FS::ObjectID object, FS::FileInfo &info) -> FS::Result<> override
	{
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});

		info = metadata(*node);
		return FS::Result<>::Ok();
	}

	auto read(FS::ObjectID object, u64 offset, CL::Span<u8> data,
	    usize &transferred) -> FS::Result<> override
	{
		transferred = 0;
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind == FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::IsDirectory {});
		if (node->kind != FS::Kind::File)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});

		usize count {
			offset >= node->size ? 0 : node->size - static_cast<usize>(offset),
		};
		if (count > data.size())
			count = data.size();

		for (usize i {}; i < count; ++i)
			data[i] = node->data[offset + i];

		transferred = count;
		return FS::Result<>::Ok();
	}

	auto write(FS::ObjectID object, u64 offset, CL::Span<u8 const> data,
	    usize &transferred) -> FS::Result<> override
	{
		transferred = 0;
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind == FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::IsDirectory {});
		if (node->kind != FS::Kind::File)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if (offset > k_max_file_size || data.size() > k_max_file_size - offset)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});
		if (data.empty())
			return FS::Result<>::Ok();

		usize const end { static_cast<usize>(offset) + data.size() };
		auto const status { grow(*node, end) };
		if (status.is_err())
			return status;

		for (usize i { node->size }; i < offset; ++i)
			node->data[i] = 0;
		for (usize i {}; i < data.size(); ++i)
			node->data[offset + i] = data[i];

		if (end > node->size)
			node->size = end;
		transferred = data.size();
		return FS::Result<>::Ok();
	}

	auto truncate(FS::ObjectID object, u64 size) -> FS::Result<> override
	{
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind == FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::IsDirectory {});
		if (node->kind != FS::Kind::File)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if (size > k_max_file_size)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		auto const status { grow(*node, size) };
		if (status.is_err())
			return status;

		for (usize i { node->size }; i < size; ++i)
			node->data[i] = 0;

		if (!size)
			release(*node);
		node->size = size;
		return FS::Result<>::Ok();
	}

	auto read_directory(FS::ObjectID object, u64 index,
	    FS::DirectoryEntry &entry, bool &found) -> FS::Result<> override
	{
		found = false;
		entry = {};
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind != FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});

		u64 ordinal {};
		usize const parent { static_cast<usize>(node - m_nodes) };
		for (auto const &child : m_entries) {
			if (!child.active || child.parent != parent || ordinal++ != index)
				continue;

			entry.info = metadata(m_nodes[child.node]);
			entry.name_size = child.name_size;
			for (usize j {}; j < child.name_size; ++j)
				entry.name[j] = child.name[j];

			found = true;
			break;
		}

		return FS::Result<>::Ok();
	}

	auto create(CL::StringView path, FS::Kind kind) -> FS::Result<> override
	{
		if (kind != FS::Kind::File && kind != FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		return create_node(path, kind, {});
	}

	auto remove(CL::StringView path, FS::RemoveMode const mode)
	    -> FS::Result<> override
	{
		usize index {};
		auto const status { lookup(path, index) };
		if (status.is_err())
			return status;
		bool const directory { m_nodes[index].kind == FS::Kind::Directory };
		if (mode == FS::RemoveMode::File && directory)
			return FS::Result<>::Err(FS::StatusV::IsDirectory {});
		if (mode == FS::RemoveMode::Directory && !directory)
			return FS::Result<>::Err(FS::StatusV::NotDirectory {});
		return erase(path, directory);
	}

	auto link(CL::StringView from, CL::StringView to) -> FS::Result<> override
	{
		usize index {};
		auto status { lookup(from, index) };
		if (status.is_err())
			return status;
		if (m_nodes[index].kind == FS::Kind::Directory)
			return FS::Result<>::Err(FS::StatusV::IsDirectory {});

		usize parent {};
		CL::StringView name {};
		status = split(to, parent, name);
		if (status.is_err())
			return status;
		if (child(parent, name) != k_max_entries)
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
		auto *const entry { available_entry() };
		if (!entry)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		assign(*entry, parent, index, name);
		++m_nodes[index].links;
		return FS::Result<>::Ok();
	}

	auto symlink(CL::StringView target, CL::StringView path)
	    -> FS::Result<> override
	{
		if (target.is_empty() || target.size() > FS::k_path_capacity)
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		return create_node(path, FS::Kind::Symlink, target);
	}

	auto readlink(FS::ObjectID object, CL::Span<char> target, usize &size)
	    -> FS::Result<> override
	{
		size = 0;
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind != FS::Kind::Symlink || target.empty())
			return FS::Result<>::Err(FS::StatusV::InvalidRequest {});

		size = node->size < target.size() ? node->size : target.size();
		for (usize i {}; i < size; ++i)
			target[i] = static_cast<char>(node->data[i]);
		return FS::Result<>::Ok();
	}

	auto rename(CL::StringView from, CL::StringView to) -> FS::Result<> override
	{
		usize old_parent {}, new_parent {};
		CL::StringView old_name {}, new_name {};
		auto status { split(from, old_parent, old_name) };
		if (status.is_err())
			return status;
		status = split(to, new_parent, new_name);
		if (status.is_err())
			return status;

		usize const source { child(old_parent, old_name) };
		if (source == k_max_entries)
			return FS::Result<>::Err(FS::StatusV::NotFound {});
		auto &entry { m_entries[source] };
		auto &node { m_nodes[entry.node] };
		usize const destination { child(new_parent, new_name) };
		if (destination != k_max_entries
		    && m_entries[destination].node == entry.node)
			return FS::Result<>::Ok();

		if (node.kind == FS::Kind::Directory) {
			usize ancestor { new_parent };
			for (;;) {
				if (ancestor == entry.node)
					return FS::Result<>::Err(FS::StatusV::InvalidPath {});
				if (!ancestor)
					break;
				ancestor = m_nodes[ancestor].parent;
			}
		}

		if (destination != k_max_entries) {
			auto const &other { m_nodes[m_entries[destination].node] };
			if (node.kind == FS::Kind::Directory
			    && other.kind != FS::Kind::Directory)
				return FS::Result<>::Err(FS::StatusV::NotDirectory {});
			if (node.kind != FS::Kind::Directory
			    && other.kind == FS::Kind::Directory)
				return FS::Result<>::Err(FS::StatusV::IsDirectory {});
			if (other.kind == FS::Kind::Directory
			    && !empty(m_entries[destination].node))
				return FS::Result<>::Err(FS::StatusV::NotEmpty {});
			drop(m_entries[destination]);
		}

		if (node.kind == FS::Kind::Directory) {
			--m_nodes[old_parent].links;
			++m_nodes[new_parent].links;
			node.parent = new_parent;
		}
		assign(entry, new_parent, entry.node, new_name);
		return FS::Result<>::Ok();
	}

	auto fallocate(FS::ObjectID object, u64 offset, u64 length,
	    FS::AllocationFlags flags) -> FS::Result<> override
	{
		auto *const node { resolve(object) };
		if (!node)
			return FS::Result<>::Err(FS::StatusV::InvalidHandle {});
		if (node->kind != FS::Kind::File)
			return node->kind == FS::Kind::Directory
			    ? FS::Result<>::Err(FS::StatusV::IsDirectory {})
			    : FS::Result<>::Err(FS::StatusV::InvalidRequest {});
		if (!length || offset > k_max_file_size
		    || length > k_max_file_size - offset)
			return FS::Result<>::Err(FS::StatusV::InvalidOffset {});
		if (flags.raw() & ~u64 { 17 })
			return FS::Result<>::Err(FS::StatusV::Unsupported {});

		usize const end { static_cast<usize>(offset + length) };
		auto const status { grow(*node, end) };
		if (status.is_err())
			return status;
		for (usize i { node->size }; i < end; ++i)
			node->data[i] = 0;
		if (flags.contains(FS::AllocationFlag::ZeroRange)) {
			for (usize i { static_cast<usize>(offset) }; i < end; ++i)
				node->data[i] = 0;
		}
		if (!flags.contains(FS::AllocationFlag::KeepSize) && end > node->size)
			node->size = end;
		return FS::Result<>::Ok();
	}

	auto fsync(FS::ObjectID object) -> FS::Result<> override
	{
		return resolve(object)
		    ? FS::Result<>::Ok()
		    : FS::Result<>::Err(FS::StatusV::InvalidHandle {});
	}
	auto sync() -> FS::Result<> override { return FS::Result<>::Ok(); }

	auto statfs(FS::FileSystemInfo &info) -> FS::Result<> override
	{
		usize free_nodes {};
		for (auto const &node : m_nodes) {
			if (!node.active)
				++free_nodes;
		}
		info = { 4096, k_memory_limit / 4096,
			(k_memory_limit - m_allocated) / 4096, k_max_nodes, free_nodes,
			k_max_name_size, false };
		return FS::Result<>::Ok();
	}

private:
	Node m_nodes[k_max_nodes] {};
	Entry m_entries[k_max_entries] {};
	usize m_allocated {};
	u64 m_next_id { 2 };

	auto resolve(FS::ObjectID object) -> Node *
	{
		for (auto &node : m_nodes) {
			if (node.active && node.references && node.id == object.value)
				return &node;
		}

		return nullptr;
	}

	auto child(usize parent, CL::StringView name) const -> usize
	{
		for (usize i {}; i < k_max_entries; ++i) {
			auto const &node { m_entries[i] };
			if (node.active && node.parent == parent
			    && CL::StringView { node.name, node.name_size } == name)
				return i;
		}

		return k_max_entries;
	}

	auto lookup(CL::StringView path, usize &index) const -> FS::Result<>
	{
		index = 0;
		usize pos {};
		while (pos < path.size()) {
			if (m_nodes[index].kind != FS::Kind::Directory)
				return FS::Result<>::Err(FS::StatusV::NotDirectory {});

			usize const start { pos };
			while (pos < path.size() && path.data()[pos] != '/')
				++pos;

			usize const entry { child(
				index, { path.data() + start, pos - start }) };
			if (entry == k_max_entries)
				return FS::Result<>::Err(FS::StatusV::NotFound {});
			index = m_entries[entry].node;
			if (pos < path.size())
				++pos;
		}

		return FS::Result<>::Ok();
	}

	auto metadata(Node const &node) const -> FS::FileInfo
	{
		return { node.size, node.kind, false, node.id, node.links,
			node.capacity };
	}

	auto empty(usize parent) const -> bool
	{
		for (auto const &entry : m_entries) {
			if (entry.active && entry.parent == parent)
				return false;
		}
		return true;
	}

	auto available_entry() -> Entry *
	{
		for (auto &entry : m_entries) {
			if (!entry.active)
				return &entry;
		}
		return nullptr;
	}

	auto assign(Entry &entry, usize parent, usize node, CL::StringView name)
	    -> void
	{
		entry.active = true;
		entry.parent = parent;
		entry.node = node;
		entry.name_size = name.size();
		for (usize i {}; i < name.size(); ++i)
			entry.name[i] = name.data()[i];
	}

	auto split(CL::StringView path, usize &parent, CL::StringView &name) const
	    -> FS::Result<>
	{
		if (path.is_empty())
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		usize start { path.size() };
		while (start && path.data()[start - 1] != '/')
			--start;
		name = { path.data() + start, path.size() - start };
		if (name.is_empty() || name.size() > k_max_name_size
		    || name == CL::StringView { "." }
		    || name == CL::StringView { ".." })
			return FS::Result<>::Err(FS::StatusV::InvalidPath {});
		auto const status { lookup(
			{ path.data(), start ? start - 1 : 0 }, parent) };
		if (status.is_err())
			return status;
		return m_nodes[parent].kind == FS::Kind::Directory
		    ? FS::Result<>::Ok()
		    : FS::Result<>::Err(FS::StatusV::NotDirectory {});
	}

	auto create_node(CL::StringView path, FS::Kind kind, CL::StringView target)
	    -> FS::Result<>
	{
		if (path.is_empty())
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
		usize parent {};
		CL::StringView name {};
		auto status { split(path, parent, name) };
		if (status.is_err())
			return status;
		if (child(parent, name) != k_max_entries)
			return FS::Result<>::Err(FS::StatusV::AlreadyExists {});
		auto *const entry { available_entry() };
		if (!entry || !m_next_id)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		for (usize i { 1 }; i < k_max_nodes; ++i) {
			auto &node { m_nodes[i] };
			if (node.active)
				continue;
			node = {};
			if (kind == FS::Kind::Symlink) {
				status = grow(node, target.size());
				if (status.is_err())
					return status;
				for (usize j {}; j < target.size(); ++j)
					node.data[j] = static_cast<u8>(target.data()[j]);
				node.size = target.size();
			}
			node.active = true;
			node.id = m_next_id++;
			node.links = kind == FS::Kind::Directory ? 2 : 1;
			node.kind = kind;
			node.parent = parent;
			assign(*entry, parent, i, name);
			if (kind == FS::Kind::Directory)
				++m_nodes[parent].links;
			return FS::Result<>::Ok();
		}
		return FS::Result<>::Err(FS::StatusV::NoSpace {});
	}

	auto collect(Node &node) -> void
	{
		if (!node.links && !node.references) {
			release(node);
			node = {};
		}
	}

	auto drop(Entry &entry) -> void
	{
		auto &node { m_nodes[entry.node] };
		if (node.kind == FS::Kind::Directory) {
			--m_nodes[entry.parent].links;
			node.links = 0;
		} else {
			--node.links;
		}
		entry = {};
		collect(node);
	}

	auto erase(CL::StringView path, bool directory) -> FS::Result<>
	{
		usize parent {};
		CL::StringView name {};
		auto const status { split(path, parent, name) };
		if (status.is_err())
			return status;
		usize const index { child(parent, name) };
		if (index == k_max_entries)
			return FS::Result<>::Err(FS::StatusV::NotFound {});
		auto &entry { m_entries[index] };
		bool const is_directory { m_nodes[entry.node].kind
			== FS::Kind::Directory };
		if (directory != is_directory)
			return is_directory
			    ? FS::Result<>::Err(FS::StatusV::IsDirectory {})
			    : FS::Result<>::Err(FS::StatusV::NotDirectory {});
		if (directory && !empty(entry.node))
			return FS::Result<>::Err(FS::StatusV::NotEmpty {});
		drop(entry);
		return FS::Result<>::Ok();
	}

	auto release(Node &node) -> void
	{
		if (node.data)
			Katline::Syscalls::sys_memory_unmap(node.data, node.capacity);
		if (!node.memory.is_invalid())
			Katline::Syscalls::sys_handle_close(node.memory);

		m_allocated -= node.capacity;
		node.data = nullptr;
		node.memory = {};
		node.capacity = 0;
		node.size = 0;
	}

	auto grow(Node &node, usize size) -> FS::Result<>
	{
		if (size <= node.capacity)
			return FS::Result<>::Ok();
		if (size > k_max_file_size)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		usize const capacity { (size + 4095) & ~usize { 4095 } };
		if (capacity > k_memory_limit - m_allocated)
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		auto const memory { Katline::Syscalls::sys_memory_create(capacity) };
		if (memory.is_err())
			return FS::Result<>::Err(FS::StatusV::NoSpace {});

		void *address {};
		auto const mapping { Katline::Syscalls::sys_memory_map(*memory, 0,
			capacity,
			Katline::MemoryMapFlags { Katline::MemoryMapFlag::Writable,
			    Katline::MemoryMapFlag::NoExecute },
			&address) };
		if (mapping.is_err()) {
			Katline::Syscalls::sys_handle_close(*memory);
			return FS::Result<>::Err(FS::StatusV::NoSpace {});
		}

		auto *const data { reinterpret_cast<u8 *>(*mapping) };
		for (usize i {}; i < node.size; ++i)
			data[i] = node.data[i];

		usize const old_size { node.size };
		release(node);
		node.memory = *memory;
		node.data = data;
		node.capacity = capacity;
		node.size = old_size;
		m_allocated += capacity;
		return FS::Result<>::Ok();
	}
};

constinit RAMFS g_filesystem {};

}

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	auto const boot { FS::startup() };
	FS::ready(boot.supervisor_endpoint, 2);
	FS::serve(g_filesystem, boot.virtualfs_endpoint);
}
