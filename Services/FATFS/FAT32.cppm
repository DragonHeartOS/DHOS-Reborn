export module FAT32;

import CommonLib;
import LibFileSystem;
import LibBlockDevice;

export namespace FS {

/// Read-only FAT32 volumes. Layout and chain validation follow sections 3, 4,
/// 6 and 7 of
/// https://academy.cba.mit.edu/classes/networking_communications/SD/FAT.pdf.
class FAT32 final : public IFileSystem {
public:
	auto mount(Storage::IBlockDevice &source) -> Result<>;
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
	struct Entry {
		u32 cluster {};
		u32 size {};
		Kind kind {};
		usize name_size {};
		char name[k_path_capacity] {};
		u64 inode {};
		u64 allocated_size {};
	};

	struct Object {
		u64 id {};
		Entry entry {};
	};

	static constexpr usize k_max_objects { 256 };
	Object m_objects[k_max_objects] {};
	u64 m_next_id { 1 };
	Storage::IBlockDevice *m_source {};
	u64 m_fat_offset {};
	u64 m_data_offset {};
	u32 m_cluster_size {};
	u32 m_cluster_count {};
	u32 m_root {};
	bool m_mounted {};

	auto read(u64 offset, u8 *data, usize size) const -> bool;
	auto cluster_offset(u32 cluster) const -> u64;
	auto valid_cluster(u32 cluster) const -> bool;
	auto validate_entry(Entry &entry) const -> Result<>;
	auto next_cluster(u32 cluster, u32 &next) const -> Result<>;
	auto directory(u32 cluster, CL::StringView name, u64 ordinal, bool by_name,
	    Entry &entry, bool &found) const -> Result<>;
	auto lookup(CL::StringView components, Entry &entry) const -> Result<>;
	auto resolve(ObjectID object) -> Object *;
	auto metadata(Entry const &entry) const -> FileInfo;
};

}

namespace {
auto short_name(u8 const *raw, char *out) -> usize
{
	usize used {};
	usize base { 8 };
	while (base && raw[base - 1] == ' ')
		--base;

	for (usize i {}; i < base; ++i) {
		auto const c { static_cast<char>(
			i == 0 && raw[i] == 5 ? 0xe5 : raw[i]) };
		out[used++] = raw[12] & 8 ? CL::to_lower(c) : c;
	}

	usize extension { 3 };
	while (extension && raw[8 + extension - 1] == ' ')
		--extension;
	if (extension)
		out[used++] = '.';

	for (usize i {}; i < extension; ++i) {
		auto const c { static_cast<char>(raw[8 + i]) };
		out[used++] = raw[12] & 16 ? CL::to_lower(c) : c;
	}

	return used;
}

auto checksum(u8 const *raw) -> u8
{
	u8 sum {};

	for (usize i {}; i < 11; ++i)
		sum = static_cast<u8>(((sum & 1) ? 0x80 : 0) + (sum >> 1) + raw[i]);

	return sum;
}

auto long_name(u16 const *raw, usize count, char *out) -> usize
{
	usize used {};

	for (usize i {}; i < count; ++i) {
		u32 code { raw[i] };
		if (code == 0) {
			if (i > 255 || i % 13 == 0 || i / 13 != (count - 1) / 13)
				return 0;
			for (usize padding { i + 1 }; padding < count; ++padding) {
				if (raw[padding] != 0xffff)
					return 0;
			}
			return used;
		}
		if (i >= 255 || code == 0xffff || code < 0x20 || code == '"'
		    || code == '*' || code == ':' || code == '<' || code == '>'
		    || code == '?' || code == '|' || code == '/' || code == '\\')
			return 0;

		if (code >= 0xd800 && code <= 0xdbff) {
			if (++i >= count || i >= 255 || raw[i] < 0xdc00 || raw[i] > 0xdfff)
				return 0;
			code = 0x10000 + ((code - 0xd800) << 10) + raw[i] - 0xdc00;
		} else if (code >= 0xdc00 && code <= 0xdfff) {
			return 0;
		}

		usize const bytes { code < 0x80 ? 1ul
			    : code < 0x800          ? 2ul
			    : code < 0x10000        ? 3ul
			                            : 4ul };
		if (bytes > FS::k_path_capacity - used)
			return 0;

		if (bytes == 1) {
			out[used++] = static_cast<char>(code);
		} else {
			out[used++] = static_cast<char>((bytes == 2          ? 0xc0u
			                                        : bytes == 3 ? 0xe0u
			                                                     : 0xf0u)
			    | (code >> (6 * (bytes - 1))));
			for (usize j { bytes - 1 }; j > 0; --j)
				out[used++] = static_cast<char>(
				    0x80u | ((code >> (6 * (j - 1))) & 0x3f));
		}
	}

	return used;
}
}

auto FS::FAT32::read(u64 offset, u8 *data, usize size) const -> bool
{
	return m_source
	    && Storage::read_bytes(*m_source, offset, CL::Span<u8> { data, size })
	           .is_ok();
}

auto FS::FAT32::valid_cluster(u32 cluster) const -> bool
{
	return cluster >= 2 && cluster < 0x0ffffff7
	    && cluster - 2 < m_cluster_count;
}

auto FS::FAT32::validate_entry(Entry &entry) const -> Result<>
{
	entry.allocated_size = 0;
	if (entry.kind == Kind::Directory && entry.size != 0)
		return Result<>::Err(StatusV::CorruptFilesystem {});
	if (!entry.cluster && entry.kind == Kind::File && !entry.size)
		return Result<>::Ok();

	u32 cluster { entry.cluster };
	u32 anchor { cluster };
	u64 power { 1 };
	u64 distance {};
	u64 const limit { entry.kind == Kind::Directory ? 1ull << 21 : 1ull << 32 };

	for (u32 count {}; count < m_cluster_count; ++count) {
		if (!valid_cluster(cluster)
		    || m_cluster_size > limit - entry.allocated_size)
			return Result<>::Err(StatusV::CorruptFilesystem {});
		entry.allocated_size += m_cluster_size;

		u32 next {};
		auto const status { next_cluster(cluster, next) };
		if (status.is_err())
			return status;
		if (next >= 0x0ffffff8) {
			if (entry.size > entry.allocated_size)
				return Result<>::Err(StatusV::CorruptFilesystem {});
			return Result<>::Ok();
		}

		// Brent's cycle check bounds corrupt chains without a volume-sized
		// bitmap.
		++distance;
		if (next == anchor)
			return Result<>::Err(StatusV::CorruptFilesystem {});
		if (distance == power) {
			anchor = next;
			power *= 2;
			distance = 0;
		}
		cluster = next;
	}
	return Result<>::Err(StatusV::CorruptFilesystem {});
}

auto FS::FAT32::cluster_offset(u32 cluster) const -> u64
{
	return m_data_offset + static_cast<u64>(cluster - 2) * m_cluster_size;
}

auto FS::FAT32::next_cluster(u32 cluster, u32 &next) const -> Result<>
{
	u8 data[4] {};
	if (!valid_cluster(cluster))
		return Result<>::Err(StatusV::CorruptFilesystem {});
	if (!read(m_fat_offset + static_cast<u64>(cluster) * 4, data, 4))
		return Result<>::Err(StatusV::IOError {});

	next = CL::little_endian<u32>(data) & 0x0fffffff;
	if (next >= 0x0ffffff8)
		return Result<>::Ok();

	return valid_cluster(next) ? Result<>::Ok()
	                           : Result<>::Err(StatusV::CorruptFilesystem {});
}

auto FS::FAT32::mount(Storage::IBlockDevice &source) -> Result<>
{
	for (auto const &object : m_objects) {
		if (object.id)
			return Result<>::Err(StatusV::PermissionDenied {});
	}

	m_mounted = false;
	m_source = &source;
	auto const geometry { source.geometry() };
	if (!Storage::valid_geometry(geometry))
		return Result<>::Err(StatusV::InvalidRequest {});

	u8 boot[512] {};
	if (!read(0, boot, sizeof(boot)))
		return Result<>::Err(StatusV::IOError {});
	if (boot[510] != 0x55 || boot[511] != 0xaa)
		return Result<>::Err(StatusV::CorruptFilesystem {});
	if (!((boot[0] == 0xeb && boot[2] == 0x90) || boot[0] == 0xe9)
	    || (boot[21] != 0xf0 && boot[21] < 0xf8))
		return Result<>::Err(StatusV::CorruptFilesystem {});

	u32 const bytes { CL::little_endian<u16>(boot + 11) };
	u32 const sectors { boot[13] };
	u32 const reserved { CL::little_endian<u16>(boot + 14) };
	u32 const fats { boot[16] };
	u32 const fat_sectors { CL::little_endian<u32>(boot + 36) };
	u32 const total { CL::little_endian<u32>(boot + 32) };
	u32 const flags { CL::little_endian<u16>(boot + 40) };

	if ((bytes != 512 && bytes != 1024 && bytes != 2048 && bytes != 4096)
	    || sectors == 0 || sectors > 128 || (sectors & (sectors - 1)) != 0
	    || reserved == 0 || fats == 0 || fat_sectors == 0
	    || CL::little_endian<u16>(boot + 17) != 0
	    || CL::little_endian<u16>(boot + 19) != 0
	    || CL::little_endian<u16>(boot + 22) != 0)
		return Result<>::Err(StatusV::CorruptFilesystem {});
	if (CL::little_endian<u16>(boot + 42) != 0)
		return Result<>::Err(StatusV::Unsupported {});

	u64 const data_sector { reserved + static_cast<u64>(fats) * fat_sectors };
	if (total <= data_sector
	    || static_cast<u64>(total) * bytes
	        > geometry.block_count * geometry.block_size)
		return Result<>::Err(StatusV::CorruptFilesystem {});

	auto const clusters { (total - data_sector) / sectors };
	if (clusters < 65525 || clusters > 0x0ffffff5
	    || (clusters + 2) * 4 > static_cast<u64>(fat_sectors) * bytes)
		return Result<>::Err(StatusV::CorruptFilesystem {});

	u32 const active_fat { (flags & 0x80) ? flags & 0xf : 0 };
	if (active_fat >= fats)
		return Result<>::Err(StatusV::CorruptFilesystem {});

	m_fat_offset
	    = (reserved + static_cast<u64>(active_fat) * fat_sectors) * bytes;
	m_data_offset = data_sector * bytes;
	m_cluster_size = bytes * sectors;
	m_cluster_count = static_cast<u32>(clusters);
	m_root = CL::little_endian<u32>(boot + 44);
	if (!valid_cluster(m_root))
		return Result<>::Err(StatusV::CorruptFilesystem {});

	u8 reserved_entries[8] {};
	if (!read(m_fat_offset, reserved_entries, sizeof(reserved_entries)))
		return Result<>::Err(StatusV::IOError {});
	auto const first { CL::little_endian<u32>(reserved_entries) & 0x0fffffff };
	auto const second { CL::little_endian<u32>(reserved_entries + 4) };
	if (first != (0x0fffff00u | boot[21])
	    || (second & 0x03ffffff) != 0x03ffffff)
		return Result<>::Err(StatusV::CorruptFilesystem {});

	Entry root { .cluster = m_root, .kind = Kind::Directory };
	auto const status { validate_entry(root) };
	if (status.is_err())
		return status;

	m_mounted = true;

	return Result<>::Ok();
}

auto FS::FAT32::directory(u32 cluster, CL::StringView name, u64 ordinal,
    bool by_name, Entry &entry, bool &found) const -> Result<>
{
	found = false;
	u16 lfn[260] {};
	u8 expected {};
	u8 lfn_sum {};
	usize lfn_count {};
	u64 index {};

	for (u32 hops {}; hops < m_cluster_count; ++hops) {
		if (!valid_cluster(cluster))
			return Result<>::Err(StatusV::CorruptFilesystem {});

		for (u32 offset {}; offset < m_cluster_size; offset += 32) {
			u8 raw[32] {};
			if (!read(cluster_offset(cluster) + offset, raw, sizeof(raw)))
				return Result<>::Err(StatusV::IOError {});
			if (raw[0] == 0)
				return Result<>::Ok();

			if (raw[0] == 0xe5) {
				expected = 0;
				lfn_count = 0;
				continue;
			}

			if ((raw[11] & 0x3f) == 0x0f) {
				u8 const sequence { static_cast<u8>(raw[0] & 0x1f) };
				if (raw[0] & 0x40) {
					expected = sequence;
					lfn_sum = raw[13];
					lfn_count = static_cast<usize>(sequence) * 13;
					for (auto &c : lfn)
						c = 0xffff;
				}

				if ((raw[0] & 0xa0) || !sequence || sequence > 20
				    || sequence != expected || raw[13] != lfn_sum
				    || raw[12] != 0 || CL::little_endian<u16>(raw + 26) != 0) {
					expected = 0;
					lfn_count = 0;
					continue;
				}

				constexpr usize k_positions[13] { 1, 3, 5, 7, 9, 14, 16, 18, 20,
					22, 24, 28, 30 };
				for (usize i {}; i < 13; ++i)
					lfn[(sequence - 1) * 13 + i]
					    = CL::little_endian<u16>(raw + k_positions[i]);
				--expected;
				continue;
			}

			Entry candidate {};
			char short_buffer[13] {};
			auto const short_size { short_name(raw, short_buffer) };
			if (expected == 0 && lfn_count && checksum(raw) == lfn_sum)
				candidate.name_size = long_name(lfn, lfn_count, candidate.name);

			expected = 0;
			lfn_count = 0;

			if (raw[11] & 8 || raw[0] == '.')
				continue;
			if (!by_name && (raw[11] & (0x02 | 0x04)))
				continue;

			if (candidate.name_size == 0) {
				candidate.name_size = short_size;
				for (usize i {}; i < short_size; ++i)
					candidate.name[i] = short_buffer[i];
			}

			bool const match { by_name
				    ? name.equals_ignore_case(CL::StringView {
				          candidate.name, candidate.name_size })
				        || name.equals_ignore_case(
				            CL::StringView { short_buffer, short_size })
				    : index++ == ordinal };
			if (!match)
				continue;

			candidate.cluster
			    = ((static_cast<u32>(CL::little_endian<u16>(raw + 20)) << 16)
			          | CL::little_endian<u16>(raw + 26))
			    & 0x0fffffff;
			candidate.size = CL::little_endian<u32>(raw + 28);
			candidate.kind = raw[11] & 16 ? Kind::Directory : Kind::File;
			candidate.inode = cluster_offset(cluster) + offset + 2;
			auto const status { validate_entry(candidate) };
			if (status.is_err())
				return status;

			entry = candidate;
			found = true;
			return Result<>::Ok();
		}

		u32 next {};
		auto const status { next_cluster(cluster, next) };
		if (status.is_err())
			return status;
		if (next >= 0x0ffffff8)
			return Result<>::Ok();
		cluster = next;
	}

	return Result<>::Err(StatusV::CorruptFilesystem {});
}

auto FS::FAT32::lookup(CL::StringView components, Entry &entry) const
    -> Result<>
{
	entry = Entry { .cluster = m_root, .kind = Kind::Directory, .inode = 1 };
	usize pos {};

	while (pos < components.size()) {
		if (entry.kind != Kind::Directory)
			return Result<>::Err(StatusV::NotDirectory {});

		auto const start { pos };
		while (pos < components.size() && components.data()[pos] != '/')
			++pos;

		bool found {};
		auto const status { directory(entry.cluster,
			{ components.data() + start, pos - start }, 0, true, entry,
			found) };
		if (status.is_err())
			return status;
		if (!found)
			return Result<>::Err(StatusV::NotFound {});
		if (pos < components.size())
			++pos;
	}

	return Result<>::Ok();
}

auto FS::FAT32::resolve(ObjectID object) -> Object *
{
	for (auto &entry : m_objects) {
		if (entry.id && entry.id == object.value)
			return &entry;
	}

	return nullptr;
}

auto FS::FAT32::open(CL::StringView path, ObjectID &object, FileInfo &info)
    -> Result<>
{
	if (!m_mounted)
		return Result<>::Err(StatusV::Unavailable {});
	if (!m_next_id)
		return Result<>::Err(StatusV::NoSpace {});

	Entry entry {};
	auto status { lookup(path, entry) };
	if (status.is_err())
		return status;
	status = validate_entry(entry);
	if (status.is_err())
		return status;

	for (auto &slot : m_objects) {
		if (slot.id)
			continue;

		slot.id = m_next_id++;
		slot.entry = entry;
		object.value = slot.id;
		info = metadata(entry);
		return Result<>::Ok();
	}

	return Result<>::Err(StatusV::NoSpace {});
}

auto FS::FAT32::close(ObjectID object) -> Result<>
{
	auto *const slot { resolve(object) };
	if (!slot)
		return Result<>::Err(StatusV::InvalidHandle {});

	*slot = {};
	return Result<>::Ok();
}

auto FS::FAT32::stat(ObjectID object, FileInfo &info) -> Result<>
{
	auto *const slot { resolve(object) };
	if (!slot)
		return Result<>::Err(StatusV::InvalidHandle {});

	info = metadata(slot->entry);
	return Result<>::Ok();
}

auto FS::FAT32::read_directory(
    ObjectID object, u64 index, DirectoryEntry &result, bool &found) -> Result<>
{
	found = false;
	result = {};
	auto *const slot { resolve(object) };
	if (!slot)
		return Result<>::Err(StatusV::InvalidHandle {});
	if (slot->entry.kind != Kind::Directory)
		return Result<>::Err(StatusV::NotDirectory {});

	Entry entry {};
	auto const status { directory(
		slot->entry.cluster, {}, index, false, entry, found) };
	if (status.is_err() || !found)
		return status;

	result.info = metadata(entry);
	result.name_size = entry.name_size;
	for (usize i {}; i < entry.name_size; ++i)
		result.name[i] = entry.name[i];

	return Result<>::Ok();
}

auto FS::FAT32::read(ObjectID object, u64 offset, CL::Span<u8> data,
    usize &transferred) -> Result<>
{
	transferred = 0;
	auto *const slot { resolve(object) };
	if (!slot)
		return Result<>::Err(StatusV::InvalidHandle {});

	auto const &entry { slot->entry };
	if (entry.kind == Kind::Directory)
		return Result<>::Err(StatusV::IsDirectory {});

	u64 count { offset >= entry.size ? 0 : entry.size - offset };
	if (count > data.size())
		count = data.size();
	if (!count)
		return Result<>::Ok();

	u32 cluster { entry.cluster };
	u64 skip { offset / m_cluster_size };
	u32 hops {};
	while (skip--) {
		if (++hops >= m_cluster_count)
			return Result<>::Err(StatusV::CorruptFilesystem {});

		auto const status { next_cluster(cluster, cluster) };
		if (status.is_err())
			return status;
		if (!valid_cluster(cluster))
			return Result<>::Err(StatusV::CorruptFilesystem {});
	}

	u64 within { offset % m_cluster_size };
	while (transferred < count) {
		u64 chunk { m_cluster_size - within };
		if (chunk > count - transferred)
			chunk = count - transferred;
		if (!read(cluster_offset(cluster) + within, data.data() + transferred,
		        chunk))
			return Result<>::Err(StatusV::IOError {});

		transferred += chunk;
		within = 0;
		if (transferred < count) {
			if (++hops >= m_cluster_count)
				return Result<>::Err(StatusV::CorruptFilesystem {});

			auto const status { next_cluster(cluster, cluster) };
			if (status.is_err())
				return status;
			if (!valid_cluster(cluster))
				return Result<>::Err(StatusV::CorruptFilesystem {});
		}
	}

	return Result<>::Ok();
}

auto FS::FAT32::write(
    ObjectID object, u64, CL::Span<u8 const>, usize &transferred) -> Result<>
{
	transferred = 0;
	return resolve(object) ? Result<>::Err(StatusV::ReadOnly {})
	                       : Result<>::Err(StatusV::InvalidHandle {});
}

auto FS::FAT32::truncate(ObjectID object, u64) -> Result<>
{
	return resolve(object) ? Result<>::Err(StatusV::ReadOnly {})
	                       : Result<>::Err(StatusV::InvalidHandle {});
}

auto FS::FAT32::create(CL::StringView, Kind) -> Result<>
{
	return m_mounted ? Result<>::Err(StatusV::ReadOnly {})
	                 : Result<>::Err(StatusV::Unavailable {});
}

auto FS::FAT32::remove(CL::StringView, RemoveMode) -> Result<>
{
	return m_mounted ? Result<>::Err(StatusV::ReadOnly {})
	                 : Result<>::Err(StatusV::Unavailable {});
}

auto FS::FAT32::metadata(Entry const &entry) const -> FileInfo
{
	return { entry.size, entry.kind, true, entry.inode, 1,
		entry.allocated_size };
}

auto FS::FAT32::fallocate(ObjectID object, u64, u64, AllocationFlags)
    -> Result<>
{
	return resolve(object) ? Result<>::Err(StatusV::ReadOnly {})
	                       : Result<>::Err(StatusV::InvalidHandle {});
}

auto FS::FAT32::fsync(ObjectID object) -> Result<>
{
	return resolve(object) ? sync() : Result<>::Err(StatusV::InvalidHandle {});
}

auto FS::FAT32::rename(CL::StringView from, CL::StringView) -> Result<>
{
	return remove(from);
}
auto FS::FAT32::link(CL::StringView from, CL::StringView) -> Result<>
{
	return remove(from);
}
auto FS::FAT32::symlink(CL::StringView, CL::StringView path) -> Result<>
{
	return remove(path);
}

auto FS::FAT32::readlink(ObjectID object, CL::Span<char>, usize &size)
    -> Result<>
{
	size = 0;
	return resolve(object) ? Result<>::Err(StatusV::InvalidRequest {})
	                       : Result<>::Err(StatusV::InvalidHandle {});
}

auto FS::FAT32::sync() -> Result<>
{
	if (!m_mounted || !m_source)
		return Result<>::Err(StatusV::Unavailable {});
	if (m_source->flush().is_err())
		return Result<>::Err(StatusV::IOError {});
	return Result<>::Ok();
}

auto FS::FAT32::statfs(FileSystemInfo &info) -> Result<>
{
	if (!m_mounted)
		return Result<>::Err(StatusV::Unavailable {});

	u64 free {};
	// FSInfo counts are advisory; scan the FAT instead of trusting stale hints.
	u8 buffer[4096] {};
	for (u64 first { 2 }; first < static_cast<u64>(m_cluster_count) + 2;) {
		u64 count { static_cast<u64>(m_cluster_count) + 2 - first };
		if (count > sizeof(buffer) / 4)
			count = sizeof(buffer) / 4;
		if (!read(m_fat_offset + first * 4, buffer, count * 4))
			return Result<>::Err(StatusV::IOError {});
		for (usize i {}; i < count; ++i) {
			if ((CL::little_endian<u32>(buffer + i * 4) & 0x0fffffff) == 0)
				++free;
		}
		first += count;
	}

	info = { m_cluster_size, m_cluster_count, free, 0, 0, 255, true };
	return Result<>::Ok();
}
