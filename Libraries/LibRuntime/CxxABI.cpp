import CommonLib;

extern "C" [[noreturn]] auto __cxa_pure_virtual() -> void
{
	CL::panic("Pure virtual function call");
}
