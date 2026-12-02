#pragma once

namespace Service {

enum class Message : unsigned long long {
	LoaderReady = 0x100,
	LoadBootExecutable = 0x101,
	Ready = 0x102,
	SetProcessManager = 0x103,
	LoadInit = 0x104,
	AuthorizeInit = 0x105,
	ActivateInit = 0x106,
	LoadService = 0x107,
	Start = 0x108,
	Stop = 0x109,
	ProcessExited = 0x10a,
	Shutdown = 0x10b,
};

inline constexpr char k_init_path[] { "initrd:/System/Init.exe" };
inline constexpr char k_service_directory[] {
	"initrd:/System/Conf/Init/Services"
};

}
