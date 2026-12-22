/* musl's, but that Mach-O has no __alias__. */
#include_next <features.h>
#ifdef __APPLE__
#undef weak_alias
#define weak_alias_as(old, new)     \
	extern __typeof(old) new;   \
	__asm__(".globl _" #new "\n.set _" #new ", _" #old)
#define weak_alias(old, new) weak_alias_as(old, new)
#endif
