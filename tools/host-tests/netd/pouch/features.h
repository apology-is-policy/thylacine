/* musl's, but the names of names.h are expanded first, and Mach-O has no __alias__. */
#include_next <features.h>
#undef weak_alias
#ifdef __APPLE__
#define weak_alias_as(old, new)     \
	extern __typeof(old) new;   \
	__asm__(".globl _" #new "\n.set _" #new ", _" #old)
#else
#define weak_alias_as(old, new) \
	extern __typeof(old) new __attribute__((__weak__, __alias__(#old)))
#endif
#define weak_alias(old, new) weak_alias_as(old, new)
