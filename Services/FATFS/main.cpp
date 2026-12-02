import CommonLib;
import LibKatline;
import LibFileSystem;
import FAT32;
import LibBlockDevice;

namespace {

constinit FS::FAT32 g_filesystem {};
constinit Storage::MemoryBlockDevice g_device {};
u64 g_image_size {};

auto kernel(Katline::KernelMessageType type, u64 id = 0)
    -> Katline::IPC::Message
{
	return FS::exchange(0, Katline::IPC::make_request(type).arg<0>(id).build());
}

auto mount_initramfs() -> FS::Result<>
{
	auto const info_reply { kernel(Katline::KernelMessageType::GetBootInfo) };
	if (info_reply.status || info_reply.handles[0].is_invalid())
		return FS::Result<>::Err(FS::StatusV::Unavailable {});

	void *address {};
	auto const initial {
		Katline::Syscalls::sys_memory_map(info_reply.handles[0], 0,
		    sizeof(Katline::BootInfoTable),
		    Katline::MemoryMapFlags { Katline::MemoryMapFlag::NoExecute },
		    &address),
	};
	if (initial.is_err()) {
		Katline::Syscalls::sys_handle_close(info_reply.handles[0]);
		return FS::Result<>::Err(FS::StatusV::Unavailable {});
	}

	auto const total {
		reinterpret_cast<Katline::BootInfoTable const *>(*initial)->total_len
	};
	Katline::Syscalls::sys_memory_unmap(
	    reinterpret_cast<void *>(*initial), sizeof(Katline::BootInfoTable));
	auto const full {
		Katline::Syscalls::sys_memory_map(info_reply.handles[0], 0, total,
		    Katline::MemoryMapFlags { Katline::MemoryMapFlag::NoExecute },
		    &address),
	};
	if (full.is_err()) {
		Katline::Syscalls::sys_handle_close(info_reply.handles[0]);
		return FS::Result<>::Err(FS::StatusV::Unavailable {});
	}

	auto const *blob { reinterpret_cast<u8 const *>(*full) };
	auto const *info { reinterpret_cast<Katline::BootInfoTable const *>(blob) };
	u64 module_id {};
	bool found {};

	auto const bounded { [total](u64 offset, u64 size) {
		return offset <= total && size <= total - offset;
	} };

	if (bounded(info->modules_offset, sizeof(Katline::BootModuleList))) {
		auto const *list {
			reinterpret_cast<Katline::BootModuleList const *>(
			    blob + info->modules_offset),
		};

		bool const valid_entries {
			list->len <= total / sizeof(Katline::BootModuleEntry)
			    && bounded(list->entries_offset,
			        list->len * sizeof(Katline::BootModuleEntry)),
		};
		if (valid_entries) {
			auto const *entries {
				reinterpret_cast<Katline::BootModuleEntry const *>(
				    blob + list->entries_offset),
			};

			for (u64 i {}; i < list->len; ++i) {
				auto const &entry { entries[i] };
				if (!bounded(entry.name_offset, entry.name_len))
					continue;

				u64 start {};
				for (u64 j {}; j < entry.name_len; ++j) {
					if (blob[entry.name_offset + j] == '/')
						start = j + 1;
				}

				constexpr char k_module_name[] { "initramfs.img" };
				if (entry.name_len - start != sizeof(k_module_name) - 1)
					continue;

				auto const module_name {
					CL::StringView {
					    reinterpret_cast<char const *>(
					        blob + entry.name_offset + start),
					    entry.name_len - start,
					},
				};

				if (module_name == CL::StringView { k_module_name }) {
					found = true;
					module_id = entry.id;
					g_image_size = entry.size;
					break;
				}
			}
		}
	}

	Katline::Syscalls::sys_memory_unmap(reinterpret_cast<void *>(*full), total);
	Katline::Syscalls::sys_handle_close(info_reply.handles[0]);
	if (!found)
		return FS::Result<>::Err(FS::StatusV::NotFound {});

	auto const module { kernel(
		Katline::KernelMessageType::GetBootModuleMemoryObjectById, module_id) };
	if (module.status || module.handles[0].is_invalid())
		return FS::Result<>::Err(FS::StatusV::Unavailable {});

	auto const mapping {
		Katline::Syscalls::sys_memory_map(module.handles[0], 0, g_image_size,
		    Katline::MemoryMapFlags { Katline::MemoryMapFlag::NoExecute },
		    &address),
	};
	Katline::Syscalls::sys_handle_close(module.handles[0]);
	if (mapping.is_err())
		return FS::Result<>::Err(FS::StatusV::Unavailable {});

	g_device = Storage::MemoryBlockDevice { CL::Span<u8 const> {
		reinterpret_cast<u8 const *>(*mapping), g_image_size } };

	return g_filesystem.mount(g_device);
}

}

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	auto const boot { FS::startup() };

	auto const status { mount_initramfs() };
	Katline::Syscalls::sys_debug_u64(0x46530002, FS::encode_status(status));
	if (status.is_err()) {
		FS::ready(boot.bootstrap_endpoint, 3, status);
		return 1;
	}

	FS::ready(boot.bootstrap_endpoint, 3);
	FS::serve(g_filesystem, boot.virtualfs_endpoint);
}
