/* Which sanitizer this is built with, as GCC says it. Clang before 22, and so Apple's, has no such macros: it is asked with
 * `__has_feature`. A part of `pion_aio_fiber.h` and of its tests. */
#ifndef PION_AIO_SANITIZE_H
#define PION_AIO_SANITIZE_H
#ifdef __has_feature
#if __has_feature(address_sanitizer) && !defined(__SANITIZE_ADDRESS__)
#define __SANITIZE_ADDRESS__ 1
#endif
#if __has_feature(thread_sanitizer) && !defined(__SANITIZE_THREAD__)
#define __SANITIZE_THREAD__ 1
#endif
#endif
/* `scripts/c-suite.sh` says which one it asked for: a compiler that tells it in a third way must not get by. Both tools have to
 * hear of every stack that a task has. ThreadSanitizer else writes past the end of its list of calls, and AddressSanitizer
 * takes all the stacks for one. */
#if defined(PION_AIO_BUILT_asan) && !defined(__SANITIZE_ADDRESS__)
#error "built with AddressSanitizer, but this compiler does not say so in a way that is known here"
#endif
#if defined(PION_AIO_BUILT_tsan) && !defined(__SANITIZE_THREAD__)
#error "built with ThreadSanitizer, but this compiler does not say so in a way that is known here"
#endif
/* With any of them, UBSan too, of which GCC tells only since version 14. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PION_AIO_CHECKED 1
#elif defined(__has_feature)
#if __has_feature(undefined_behavior_sanitizer)
#define PION_AIO_CHECKED 1
#endif
#endif
/* Everything takes longer: with one of these, and by the clock of `scripts/slow-machine.sh`, which says so itself. */
#if (defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)) && !defined(PION_AIO_SLOW)
#define PION_AIO_SLOW 1
#endif
#endif
