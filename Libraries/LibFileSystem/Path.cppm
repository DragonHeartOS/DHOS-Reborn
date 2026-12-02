export module LibFileSystem:Path;

import CommonLib;

export namespace FS {

constexpr usize k_path_capacity { 512 };

namespace PathErrorsV {
struct Empty { };
struct InvalidPrefix { };
struct InvalidComponent { };
struct NotAbsolute { };
struct AboveRoot { };
struct BufferTooSmall { };
struct OutOfMemory { };
}

using PathError = CL::Error<PathErrorsV::Empty, PathErrorsV::InvalidPrefix,
    PathErrorsV::InvalidComponent, PathErrorsV::NotAbsolute,
    PathErrorsV::AboveRoot, PathErrorsV::BufferTooSmall,
    PathErrorsV::OutOfMemory>;
template<typename T> using PathResult = CL::Result<T, PathError>;

struct PathView {
	CL::StringView prefix {};
	CL::StringView components {};
	bool absolute {};
	bool trailing_separator {};
};

auto parse_path(CL::StringView input) -> PathResult<PathView>;
auto normalize_absolute_path(CL::StringView input) -> PathResult<CL::String>;
auto resolve_path(CL::StringView input, CL::StringView working_directory)
    -> PathResult<CL::String>;

}

namespace {

constexpr auto is_identifier_char(char const c) -> bool
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
	    || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
}

auto make_path(CL::StringView const text) -> FS::PathResult<CL::String>
{
	auto result { CL::String::make(text) };
	if (result.is_err())
		return FS::PathResult<CL::String>::Err(FS::PathErrorsV::OutOfMemory {});
	return FS::PathResult<CL::String>::Ok(CL::move(*result));
}

}

auto FS::parse_path(CL::StringView const input) -> PathResult<PathView>
{
	auto const *const data { input.data() };
	auto const size { input.size() };
	if (size == 0 || !data)
		return PathResult<PathView>::Err(PathErrorsV::Empty {});
	if (size > k_path_capacity)
		return PathResult<PathView>::Err(PathErrorsV::BufferTooSmall {});

	usize colon { size };
	for (usize i {}; i < size; ++i) {
		if (data[i] == ':') {
			colon = i;
			break;
		}
		if (data[i] == '/')
			break;
	}

	PathView path {};
	usize start {};
	if (colon != size) {
		if (colon == 0)
			return PathResult<PathView>::Err(PathErrorsV::InvalidPrefix {});
		if (!CL::range(colon).every(
		        [&](usize i) { return is_identifier_char(data[i]); }))
			return PathResult<PathView>::Err(PathErrorsV::InvalidPrefix {});
		path.prefix = CL::StringView { data, colon };
		path.absolute = true;
		start = colon + 1;
		if (start < size) {
			if (data[start] != '/')
				return PathResult<PathView>::Err(PathErrorsV::InvalidPrefix {});
			++start;
		}
	}

	usize component_start { start };
	for (usize i { start }; i < size; ++i) {
		if (data[i] == '/') {
			if (i == component_start)
				return PathResult<PathView>::Err(
				    PathErrorsV::InvalidComponent {});
			component_start = i + 1;
		} else if (static_cast<u8>(data[i]) < 0x20 || data[i] == 0x7f
		    || data[i] == ':' || data[i] == '\\') {
			return PathResult<PathView>::Err(PathErrorsV::InvalidComponent {});
		}
	}
	path.components = CL::StringView { data + start, size - start };
	path.trailing_separator = data[size - 1] == '/';
	return PathResult<PathView>::Ok(path);
}

auto FS::normalize_absolute_path(CL::StringView const input)
    -> PathResult<CL::String>
{
	auto const parsed { parse_path(input) };
	if (parsed.is_err())
		return PathResult<CL::String>::Err(parsed.unwrap_err());
	if (!parsed->absolute)
		return PathResult<CL::String>::Err(PathErrorsV::NotAbsolute {});

	char output[k_path_capacity] {};
	auto const prefix_size { parsed->prefix.size() };
	if (prefix_size >= sizeof(output))
		return PathResult<CL::String>::Err(PathErrorsV::BufferTooSmall {});

	for (usize i {}; i < prefix_size; ++i)
		output[i] = parsed->prefix.data()[i];
	output[prefix_size] = ':';
	auto const root_size { prefix_size + 1 };
	usize used { root_size };

	auto const components { parsed->components };
	usize pos {};
	while (pos < components.size()) {
		auto const start { pos };
		while (pos < components.size() && components.data()[pos] != '/')
			++pos;
		auto const length { pos - start };
		if (pos < components.size())
			++pos;
		if (length == 1 && components.data()[start] == '.')
			continue;
		if (length == 2 && components.data()[start] == '.'
		    && components.data()[start + 1] == '.') {
			if (used == root_size)
				return PathResult<CL::String>::Err(PathErrorsV::AboveRoot {});
			while (used > root_size && output[used - 1] != '/')
				--used;
			--used;
			continue;
		}
		if (used >= sizeof(output) || length > sizeof(output) - used - 1)
			return PathResult<CL::String>::Err(PathErrorsV::BufferTooSmall {});
		output[used++] = '/';
		for (usize i {}; i < length; ++i)
			output[used++] = components.data()[start + i];
	}
	return make_path({ output, used });
}

auto FS::resolve_path(CL::StringView const input,
    CL::StringView const working_directory) -> PathResult<CL::String>
{
	auto const parsed { parse_path(input) };
	if (parsed.is_err())
		return PathResult<CL::String>::Err(parsed.unwrap_err());
	if (parsed->absolute)
		return normalize_absolute_path(input);

	auto const base { normalize_absolute_path(working_directory) };
	if (base.is_err())
		return PathResult<CL::String>::Err(base.unwrap_err());
	if (base->size() >= k_path_capacity
	    || input.size() > k_path_capacity - base->size() - 1)
		return PathResult<CL::String>::Err(PathErrorsV::BufferTooSmall {});

	char combined[k_path_capacity] {};
	for (usize i {}; i < base->size(); ++i)
		combined[i] = (*base)[i];
	combined[base->size()] = '/';
	for (usize i {}; i < input.size(); ++i)
		combined[base->size() + 1 + i] = input.data()[i];
	return normalize_absolute_path(
	    { combined, base->size() + 1 + input.size() });
}
