export module LibBlockDevice;

import CommonLib;

export namespace Storage {

namespace StatusV {
struct InvalidRequest { };
struct OutOfRange { };
struct ReadOnly { };
struct IOError { };
struct Unavailable { };
}

using Status = CL::Error<StatusV::InvalidRequest, StatusV::OutOfRange,
    StatusV::ReadOnly, StatusV::IOError, StatusV::Unavailable>;
template<typename T = void> using Result = CL::Result<T, Status>;

struct Geometry {
	u64 block_count {};
	u32 block_size {};
};

/// Block transfers use whole logical blocks so filesystems need not depend on
/// a device's transport or DMA requirements. Buffers need no special alignment.
struct IBlockDevice {
	virtual ~IBlockDevice() = default;
	virtual auto geometry() const -> Geometry = 0;
	virtual auto read_blocks(u64 first, CL::Span<u8> data) -> Result<> = 0;
	virtual auto write_blocks(u64 first, CL::Span<u8 const> data) -> Result<>
	    = 0;
	virtual auto flush() -> Result<> = 0;
};

constexpr usize k_max_block_size { 4096 };

inline constexpr auto valid_geometry(Geometry const info) -> bool
{
	return info.block_size && info.block_size <= k_max_block_size
	    && (info.block_size & (info.block_size - 1)) == 0
	    && info.block_count <= ~u64 { 0 } / info.block_size;
}

inline constexpr auto valid_transfer(
    Geometry const info, u64 const first, usize const size) -> bool
{
	return valid_geometry(info) && size % info.block_size == 0
	    && first <= info.block_count
	    && size / info.block_size <= info.block_count - first;
}

inline auto read_bytes(IBlockDevice &device, u64 offset, CL::Span<u8> data)
    -> Result<>
{
	auto const info { device.geometry() };
	if (!valid_geometry(info))
		return Result<>::Err(StatusV::InvalidRequest {});

	u64 const capacity { info.block_count * info.block_size };
	if (offset > capacity || data.size() > capacity - offset)
		return Result<>::Err(StatusV::OutOfRange {});

	u8 block[k_max_block_size] {};
	usize done {};

	while (done < data.size()) {
		u64 const first { offset / info.block_size };
		usize const within { static_cast<usize>(offset % info.block_size) };
		usize count { info.block_size - within };
		if (count > data.size() - done)
			count = data.size() - done;

		auto const status {
			device.read_blocks(first, CL::Span<u8> { block, info.block_size }),
		};
		if (status.is_err())
			return status;

		for (usize i {}; i < count; ++i)
			data[done + i] = block[within + i];

		done += count;
		offset += count;
	}

	return Result<>::Ok();
}

struct MemoryBlockDevice final : IBlockDevice {
	MemoryBlockDevice() = default;

	explicit MemoryBlockDevice(CL::Span<u8 const> bytes, u32 block_size = 512)
	    : m_data { bytes.data() }
	    , m_size { bytes.size() }
	    , m_block_size { block_size }
	{
	}

	explicit MemoryBlockDevice(CL::Span<u8> bytes, u32 block_size = 512)
	    : m_data { bytes.data() }
	    , m_writable { bytes.data() }
	    , m_size { bytes.size() }
	    , m_block_size { block_size }
	{
	}

	auto geometry() const -> Geometry override
	{
		if (!m_data || !m_block_size || m_size % m_block_size)
			return {};

		return { m_size / m_block_size, m_block_size };
	}

	auto read_blocks(u64 first, CL::Span<u8> data) -> Result<> override
	{
		if (!valid_transfer(geometry(), first, data.size()))
			return Result<>::Err(StatusV::OutOfRange {});

		for (usize i {}; i < data.size(); ++i)
			data[i] = m_data[first * m_block_size + i];

		return Result<>::Ok();
	}

	auto write_blocks(u64 first, CL::Span<u8 const> data) -> Result<> override
	{
		if (!m_writable)
			return Result<>::Err(StatusV::ReadOnly {});
		if (!valid_transfer(geometry(), first, data.size()))
			return Result<>::Err(StatusV::OutOfRange {});

		for (usize i {}; i < data.size(); ++i)
			m_writable[first * m_block_size + i] = data[i];

		return Result<>::Ok();
	}

	auto flush() -> Result<> override { return Result<>::Ok(); }

private:
	u8 const *m_data {};
	u8 *m_writable {};
	usize m_size {};
	u32 m_block_size { 512 };
};

/// A bounded view of another device keeps filesystem offsets relative to the
/// volume and prevents transfers from escaping the selected partition.
struct PartitionBlockDevice final : IBlockDevice {
	auto initialize(IBlockDevice &device, u64 first, u64 count) -> Result<>
	{
		auto const info { device.geometry() };
		if (!valid_geometry(info) || first > info.block_count
		    || count > info.block_count - first)
			return Result<>::Err(StatusV::OutOfRange {});

		m_device = &device;
		m_first = first;
		m_count = count;
		return Result<>::Ok();
	}

	auto geometry() const -> Geometry override
	{
		if (!m_device)
			return {};

		auto const info { m_device->geometry() };
		return { m_count, info.block_size };
	}

	auto read_blocks(u64 first, CL::Span<u8> data) -> Result<> override
	{
		if (!m_device)
			return Result<>::Err(StatusV::Unavailable {});
		if (!valid_transfer(geometry(), first, data.size()))
			return Result<>::Err(StatusV::OutOfRange {});

		return m_device->read_blocks(m_first + first, data);
	}

	auto write_blocks(u64 first, CL::Span<u8 const> data) -> Result<> override
	{
		if (!m_device)
			return Result<>::Err(StatusV::Unavailable {});
		if (!valid_transfer(geometry(), first, data.size()))
			return Result<>::Err(StatusV::OutOfRange {});

		return m_device->write_blocks(m_first + first, data);
	}

	auto flush() -> Result<> override
	{
		if (!m_device)
			return Result<>::Err(StatusV::Unavailable {});
		return m_device->flush();
	}

private:
	IBlockDevice *m_device {};
	u64 m_first {};
	u64 m_count {};
};

}
