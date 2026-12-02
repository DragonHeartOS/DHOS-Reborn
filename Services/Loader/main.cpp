#include <string.h>
#include "../ServiceProtocol.hpp"

import CommonLib;
import LibKatline;
import LibFileSystem;

namespace {

static constexpr u64 k_boot_cookie_base { 0x42554f5453544152ull };
static constexpr u64 k_bootstrap_endpoint_mailbox { 0x00000000fff00000ull };
static constexpr u64 k_user_stack_size { 0x10000 };
static constexpr u64 k_user_stack_top { 0x00007fffffffe000ull };
u64 g_loader_endpoint {};

u64 g_process_manager {};
u64 g_virtualfs {};
u64 g_init {};
bool g_active {};

namespace ELF {

constexpr u16 EI_NIDENT { 16 };
constexpr u16 ET_EXEC { 2 };
constexpr u16 ET_DYN { 3 };
constexpr u32 PT_LOAD { 1 };
constexpr u32 PF_X { 1u << 0 };
constexpr u32 PF_W { 1u << 1 };

struct Header {
	unsigned char e_ident[EI_NIDENT];
	u16 e_type;
	u16 e_machine;
	u32 e_version;
	u64 e_entry;
	u64 e_phoff;
	u64 e_shoff;
	u32 e_flags;
	u16 e_ehsize;
	u16 e_phentsize;
	u16 e_phnum;
	u16 e_shentsize;
	u16 e_shnum;
	u16 e_shstrndx;
};

struct ProgramHeader {
	u32 p_type;
	u32 p_flags;
	u64 p_offset;
	u64 p_vaddr;
	u64 p_paddr;
	u64 p_filesz;
	u64 p_memsz;
	u64 p_align;
};

} // namespace ELF

static auto next_cookie() -> u64
{
	static u64 cookie { k_boot_cookie_base };
	return ++cookie;
}

[[noreturn]] static auto fatal(u64 code) -> void
{
	Katline::Syscalls::sys_exit(static_cast<i32>(code));
	__builtin_trap();
}

static auto send_message(u64 endpoint, Katline::IPC::Message const &message)
    -> bool
{
	for (;;) {
		auto const res { Katline::Syscalls::sys_ipc_send(
			endpoint, &message, 0) };
		if (res.is_ok())
			return true;
		if (!res.unwrap_err()
		        .template is<Katline::Syscalls::ErrorsV::QueueFull>())
			return false;
	}
}

static auto send_kernel_message(Katline::KernelMessageType type)
    -> Katline::IPC::Message
{
	auto builder { Katline::IPC::make_request(type).cookie(next_cookie()) };
	auto const request { builder.build() };
	if (!send_message(0, request))
		fatal(1);

	for (;;) {
		Katline::IPC::Message reply {};
		auto const res { Katline::Syscalls::sys_ipc_receive(&reply, 0) };
		if (res.is_err()) {
			Katline::Syscalls::sys_yield();
			continue;
		}
		if (reply.cookie == request.cookie)
			return reply;
	}
}

static auto bootstrap_endpoint() -> u64
{
	auto const *mailbox {
		reinterpret_cast<u64 const *>(k_bootstrap_endpoint_mailbox),
	};
	return mailbox ? *mailbox : 0;
}

static auto raw_thread_create(Katline::Handle process, u64 entry, u64 stack)
    -> Katline::Handle
{
	auto const raw {
		Katline::Syscalls::syscall_raw(
		    static_cast<u64>(Katline::Syscalls::SyscallNumber::ThreadCreate),
		    process.id, entry, stack, 0, 0),
	};
	Katline::Syscalls::sys_debug_u64(0x1001, raw);
	if (static_cast<i64>(raw) < 0)
		return {};
	return Katline::Handle { raw };
}

static auto raw_thread_start(Katline::Handle thread) -> bool
{
	auto const raw {
		Katline::Syscalls::syscall_raw(
		    static_cast<u64>(Katline::Syscalls::SyscallNumber::ThreadStart),
		    thread.id, 0, 0, 0, 0),
	};
	return static_cast<i64>(raw) >= 0;
}

static auto raw_process_memory_map(Katline::ProcessMemoryMapOptions *options)
    -> i64
{
	return static_cast<i64>(Katline::Syscalls::syscall_raw(
	    static_cast<u64>(Katline::Syscalls::SyscallNumber::ProcessMemoryMap),
	    reinterpret_cast<u64>(options), 0, 0, 0, 0));
}

template<typename T>
static auto map_memory_object(Katline::Handle handle, u64 offset, u64 size,
    Katline::MemoryMapFlags flags, void **mapped_out) -> T *
{
	auto const res {
		Katline::Syscalls::sys_memory_map(
		    handle, offset, size, flags, mapped_out),
	};
	if (res.is_err())
		return nullptr;
	return reinterpret_cast<T *>(*res);
}

static auto page_flags_for_loaded_image(
    ELF::ProgramHeader const *program_headers, u16 phnum, u64 page_base,
    u64 page_size, Katline::MemoryMapFlags *flags_out) -> bool
{
	Katline::MemoryMapFlags flags {};
	auto const page_end { page_base + page_size };
	bool overlaps {};
	bool executable {};

	for (u16 i {}; i < phnum; ++i) {
		auto const &segment { program_headers[i] };
		if (segment.p_type != ELF::PT_LOAD || segment.p_memsz == 0)
			continue;
		auto const segment_end { segment.p_vaddr + segment.p_memsz };
		if (page_base >= segment_end || page_end <= segment.p_vaddr)
			continue;
		overlaps = true;
		if ((segment.p_flags & ELF::PF_W) != 0)
			flags |= Katline::MemoryMapFlag::Writable;
		executable |= (segment.p_flags & ELF::PF_X) != 0;
	}

	if (!executable)
		flags |= Katline::MemoryMapFlag::NoExecute;
	if (flags_out)
		*flags_out = flags;
	return overlaps;
}

static auto load_elf_into_new_process(void const *image, u64 image_size,
    u64 page_size, Katline::ProcessCapabilityFlags capabilities,
    u64 virtualfs_endpoint, CL::StringView mount, u64 *endpoint_out,
    u64 supervisor) -> u64
{
	if (!image || image_size < sizeof(ELF::Header) || page_size == 0)
		return 1;

	auto const *header { reinterpret_cast<ELF::Header const *>(image) };
	if (header->e_ident[0] != 0x7f || header->e_ident[1] != 'E'
	    || header->e_ident[2] != 'L' || header->e_ident[3] != 'F')
		return 2;
	if (header->e_phentsize != sizeof(ELF::ProgramHeader))
		return 3;
	if (header->e_type != ELF::ET_EXEC && header->e_type != ELF::ET_DYN)
		return 4;
	if (header->e_phoff
	        + static_cast<u64>(header->e_phnum) * header->e_phentsize
	    > image_size)
		return 5;

	auto const process_res { Katline::Syscalls::sys_process_create() };
	if (process_res.is_err())
		return 6;
	auto const process { process_res.get_ok_unsafe() };

	if (capabilities.any()) {
		auto const grant_res {
			Katline::Syscalls::sys_process_grant_capabilities(
			    process, capabilities),
		};
		if (grant_res.is_err()) {
			Katline::Syscalls::sys_handle_close(process);
			return 7;
		}
	}

	auto const *program_headers {
		reinterpret_cast<ELF::ProgramHeader const *>(
		    static_cast<u8 const *>(image) + header->e_phoff),
	};

	bool found_load {};
	u64 min_vaddr { ~0ull };
	u64 max_vaddr {};
	for (u16 i {}; i < header->e_phnum; ++i) {
		auto const &segment { program_headers[i] };
		if (segment.p_type != ELF::PT_LOAD)
			continue;
		found_load = true;
		min_vaddr = min_vaddr < segment.p_vaddr ? min_vaddr : segment.p_vaddr;
		max_vaddr = max_vaddr > segment.p_vaddr + segment.p_memsz
		    ? max_vaddr
		    : segment.p_vaddr + segment.p_memsz;
	}
	if (!found_load || max_vaddr <= min_vaddr)
		return 16;

	auto const load_base { CL::Memory::align_down(min_vaddr, page_size) };
	auto const total_size { CL::Memory::align_up(
		max_vaddr - load_base, page_size) };
	auto const image_handle_res {
		Katline::Syscalls::sys_memory_create(total_size),
	};
	if (image_handle_res.is_err())
		return 17;
	auto const image_handle { image_handle_res.get_ok_unsafe() };

	void *image_local_map {};
	auto *image_local {
		map_memory_object<u8>(image_handle, 0, total_size,
		    Katline::MemoryMapFlags { Katline::MemoryMapFlag::Writable },
		    &image_local_map),
	};
	if (!image_local) {
		Katline::Syscalls::sys_handle_close(image_handle);
		return 18;
	}

	for (u16 i {}; i < header->e_phnum; ++i) {
		auto const &segment { program_headers[i] };
		if (segment.p_type != ELF::PT_LOAD)
			continue;
		if (segment.p_filesz > segment.p_memsz
		    || segment.p_offset + segment.p_filesz > image_size)
			return 8;

		memcpy(image_local + (segment.p_vaddr - load_base),
		    static_cast<u8 const *>(image) + segment.p_offset,
		    static_cast<unsigned long>(segment.p_filesz));
		if (segment.p_memsz > segment.p_filesz) {
			memset(
			    image_local + (segment.p_vaddr - load_base) + segment.p_filesz,
			    0,
			    static_cast<unsigned long>(segment.p_memsz - segment.p_filesz));
		}
	}

	auto const page_count { total_size / page_size };
	for (u64 page_index {}; page_index < page_count;) {
		auto const page_base { load_base + page_index * page_size };
		Katline::MemoryMapFlags flags {};
		if (!page_flags_for_loaded_image(program_headers, header->e_phnum,
		        page_base, page_size, &flags)) {
			++page_index;
			continue;
		}

		auto const run_start { page_index };
		do {
			++page_index;
			Katline::MemoryMapFlags next_flags {};
			if (page_index >= page_count
			    || !page_flags_for_loaded_image(program_headers,
			        header->e_phnum, load_base + page_index * page_size,
			        page_size, &next_flags)
			    || next_flags != flags)
				break;
		} while (true);

		Katline::ProcessMemoryMapOptions options {
			.process = process,
			.memory_object = image_handle,
			.offset = run_start * page_size,
			.size = (page_index - run_start) * page_size,
			.flags = flags,
			.addr = reinterpret_cast<void *>(load_base + run_start * page_size),
		};
		if (raw_process_memory_map(&options) < 0) {
			Katline::Syscalls::sys_memory_unmap(image_local_map, total_size);
			Katline::Syscalls::sys_handle_close(image_handle);
			return 11;
		}
	}

	Katline::Syscalls::sys_memory_unmap(image_local_map, total_size);
	Katline::Syscalls::sys_handle_close(image_handle);

	auto const stack_handle_res {
		Katline::Syscalls::sys_memory_create(k_user_stack_size),
	};
	if (stack_handle_res.is_err())
		return 12;
	auto const stack_handle { stack_handle_res.get_ok_unsafe() };
	Katline::ProcessMemoryMapOptions stack_options {
		.process = process,
		.memory_object = stack_handle,
		.offset = 0,
		.size = k_user_stack_size,
		.flags = Katline::MemoryMapFlags {
			Katline::MemoryMapFlag::Writable,
			Katline::MemoryMapFlag::NoExecute,
		},
		.addr = reinterpret_cast<void *>(k_user_stack_top - k_user_stack_size),
	};
	if (raw_process_memory_map(&stack_options) < 0) {
		Katline::Syscalls::sys_handle_close(stack_handle);
		Katline::Syscalls::sys_handle_close(process);
		return 13;
	}
	Katline::Syscalls::sys_handle_close(stack_handle);

	auto startup_mapping { FS::allocate() };
	if (!startup_mapping.packet) {
		startup_mapping.close();
		return 16;
	}
	*reinterpret_cast<FS::Startup *>(startup_mapping.packet)
	    = { bootstrap_endpoint(), virtualfs_endpoint, g_loader_endpoint,
		    g_process_manager, supervisor };
	Katline::ProcessMemoryMapOptions startup_options {
		.process = process,
		.memory_object = startup_mapping.handle,
		.offset = 0,
		.size = sizeof(FS::Startup),
		.flags = Katline::MemoryMapFlags { Katline::MemoryMapFlag::NoExecute },
		.addr = reinterpret_cast<void *>(FS::k_startup_address),
	};
	auto const startup_status { raw_process_memory_map(&startup_options) };
	startup_mapping.close();
	if (startup_status < 0)
		return 16;

	u64 info_size { 512 };
	alignas(Katline::ProcessInfo) u8 info_storage[512] {};
	auto *info { reinterpret_cast<Katline::ProcessInfo *>(info_storage) };
	if (Katline::Syscalls::sys_get_process_info(process, info, &info_size)
	        .is_err())
		return 17;
	*endpoint_out = info->endpoint_id;
	if (!mount.is_empty()) {
		if (!FS::register_backend(virtualfs_endpoint, info->endpoint_id, mount))
			return 18;
	}

	auto const thread { raw_thread_create(
		process, header->e_entry, k_user_stack_top) };
	if (thread.is_invalid()) {
		if (!mount.is_empty())
			FS::unregister_backend(virtualfs_endpoint, *endpoint_out, mount);
		Katline::Syscalls::sys_handle_close(process);
		return 14;
	}

	if (!raw_thread_start(thread)) {
		if (!mount.is_empty())
			FS::unregister_backend(virtualfs_endpoint, *endpoint_out, mount);
		Katline::Syscalls::sys_handle_close(thread);
		Katline::Syscalls::sys_handle_close(process);
		return 15;
	}

	Katline::Syscalls::sys_handle_close(thread);
	Katline::Syscalls::sys_handle_close(process);
	return 0;
}

auto load_from_initramfs(CL::StringView path, u64 page_size, u64 supervisor,
    u64 &endpoint) -> u64
{
	auto const parsed { FS::parse_path(path) };
	if (parsed.is_err() || !parsed->absolute
	    || parsed->prefix != CL::StringView { "initrd" })
		return 20;
	FS::Client filesystem { g_virtualfs };
	FS::FileHandle file {};
	FS::FileInfo info {};
	if (filesystem.open(path, FS::OpenMode::Read, file, info).is_err())
		return 21;
	u64 status { 22 };
	if (info.kind == FS::Kind::File && info.size && info.size <= 16 * 1024 * 1024) {
		auto const memory { Katline::Syscalls::sys_memory_create(info.size) };
		if (memory.is_ok()) {
			void *address {};
			auto const mapping { Katline::Syscalls::sys_memory_map(*memory, 0,
				info.size, Katline::MemoryMapFlags {
				    Katline::MemoryMapFlag::Writable,
				    Katline::MemoryMapFlag::NoExecute }, &address) };
			if (mapping.is_ok()) {
				address = reinterpret_cast<void *>(*mapping);
				usize read {};
				if (filesystem.read(file,
				        CL::Span<u8> { reinterpret_cast<u8 *>(address), info.size }, read).is_ok()
				    && read == info.size)
					status = load_elf_into_new_process(address, info.size, page_size,
					    {}, g_virtualfs, {}, &endpoint, supervisor);
				Katline::Syscalls::sys_memory_unmap(address, info.size);
			}
			Katline::Syscalls::sys_handle_close(*memory);
		}
	}
	filesystem.close(file);
	return status;
}

} // namespace

extern "C" auto dhos_main(CL::Span<CL::StringView>,
    CL::HashMap<CL::StringView, CL::StringView>) -> int
{
	Katline::Syscalls::sys_debug_u64(0x1002, 1);
	auto current { Katline::Syscalls::sys_get_process_current() };
	if (current.is_err())
		fatal(7);
	u64 info_size { 512 };
	alignas(Katline::ProcessInfo) u8 info_storage[512] {};
	auto *info { reinterpret_cast<Katline::ProcessInfo *>(info_storage) };
	if (Katline::Syscalls::sys_get_process_info(*current, info, &info_size)
	        .is_err())
		fatal(7);
	g_loader_endpoint = info->endpoint_id;
	Katline::Syscalls::sys_handle_close(*current);
	auto const page_size_reply {
		send_kernel_message(Katline::KernelMessageType::GetPageSize),
	};
	auto const page_size { page_size_reply.args[0] };
	if (page_size == 0)
		fatal(2);
	Katline::Syscalls::sys_debug_u64(0x1002, 2);

	auto const ready_message {
		Katline::IPC::make_request(Service::Message::LoaderReady)
		    .cookie(next_cookie())
		    .build(),
	};
	auto const bootstrap_ep { bootstrap_endpoint() };
	if (bootstrap_ep == 0 || !send_message(bootstrap_ep, ready_message))
		fatal(6);
	Katline::Syscalls::sys_debug_u64(0x1002, 3);

	Katline::Syscalls::sys_debug_u64(0x1002, 4);
	for (;;) {
		auto const request { FS::receive() };
		auto const type { Katline::IPC::type_of<Service::Message>(request) };
		bool const bootstrap { request.sender == bootstrap_ep && !g_active };
		u64 child_endpoint {};
		u64 status { 1 };
		auto handle { request.handles[0] };
		if (bootstrap && type == Service::Message::LoadBootExecutable
		    && !g_process_manager) {
			status = load_elf_into_new_process(
			    reinterpret_cast<void const *>(request.args[0]), request.args[1],
			    page_size, Katline::ProcessCapabilityFlags { request.args[2] },
			    request.args[3], { reinterpret_cast<char const *>(request.args[4]),
			        request.args[5] }, &child_endpoint, bootstrap_ep);
		} else if (bootstrap && type == Service::Message::SetProcessManager
		    && !g_process_manager && request.args[0] && request.args[1]) {
			g_process_manager = request.args[0];
			g_virtualfs = request.args[1];
			status = 0;
		} else if (bootstrap && type == Service::Message::LoadInit
		    && g_process_manager && !g_init) {
			status = load_from_initramfs(Service::k_init_path, page_size, 0,
			    child_endpoint);
			if (!status)
				g_init = child_endpoint;
		} else if (bootstrap && type == Service::Message::ActivateInit
		    && g_init && request.args[0] == g_init) {
			FS::Packet packet {};
			packet.offset = g_init;
			if (FS::call(g_virtualfs, FS::Operation::SetMountManager, packet).is_ok()) {
				g_active = true;
				status = FS::send(g_init,
				    Katline::IPC::make_request(type).build()) ? 0 : 1;
			}
		} else if (g_active && request.sender == g_process_manager
		    && type == Service::Message::LoadService && !handle.is_invalid()) {
			auto mapping { FS::map(handle) };
			handle = {};
			char path[FS::k_path_capacity] {};
			usize length {};
			if (mapping.packet) {
				length = mapping.packet->path_size;
				if (length <= sizeof(path))
					memcpy(path, mapping.packet->path, length);
			}
			mapping.close();
			if (length && length <= sizeof(path))
				status = load_from_initramfs({ path, length }, page_size, g_init,
				    child_endpoint);
		}
		if (!handle.is_invalid())
			Katline::Syscalls::sys_handle_close(handle);
		for (usize i { 1 }; i < 4; ++i) {
			if (!request.handles[i].is_invalid())
				Katline::Syscalls::sys_handle_close(request.handles[i]);
		}
		if (request.sender)
			FS::send(request.sender, Katline::IPC::make_reply(request, type, status)
			    .arg<0>(status ? 0 : child_endpoint).build());
	}

}
