/* Internal seams shared by platform implementations and focused tests. */
#ifndef CBM_PLATFORM_INTERNAL_H
#define CBM_PLATFORM_INTERNAL_H

#include <stdint.h>

#ifndef _WIN32
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* Resolve the home without changing its spelling before filesystem lookup. */
bool cbm_posix_home_dir(char *out, size_t capacity);

#ifdef __linux__
typedef enum { CBM_ACCOUNT_NAME, CBM_ACCOUNT_HOME } cbm_account_field_t;

/* Read a local account field. Returns true only if a nonempty value fits.
 * Callers displaying a diagnostic may use a truncated value on failure. */
bool cbm_linux_account_field(uid_t uid, cbm_account_field_t field, char *out, size_t capacity);
#endif
#endif

/* Convert a monotonic counter to nanoseconds using its ticks-per-second
 * frequency. Kept outside the Windows guard so arithmetic edge cases can be
 * verified on every supported build host. */
uint64_t cbm_platform_scale_counter_ns(uint64_t counter, uint64_t frequency);

#endif /* CBM_PLATFORM_INTERNAL_H */
