// The little of a C++ runtime that OpenH264 needs, so that the bundled libraries need none. It is compiled without
// exceptions and with -fcheck-new: it looks itself whether it got the memory.
// Compiled into the bundled libraries with hidden symbols: a program's own operators stay as they are.
#include <cstddef>
#include <cstdlib>

void *operator new(std::size_t size) { return std::malloc(size); }
void *operator new[](std::size_t size) { return std::malloc(size); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
extern "C" void __cxa_pure_virtual() { std::abort(); }
