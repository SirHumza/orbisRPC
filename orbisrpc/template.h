/* template.h - tiny %token% expander for configurable presence text.
 *
 * Supported placeholders:
 *   %name%      game / activity name        (e.g. Minecraft)
 *   %cusacode%  title id                    (e.g. CUSA00265)
 *   %titleid%   alias for %cusacode%
 *   %firmware%  console firmware version    (e.g. 9.00)
 *   %fwversion% alias for %firmware%
 *   %version%   orbisRPC release version    (e.g. 1.1)
 *   %platform%  "PlayStation 4"
 *
 * Unknown placeholders are left verbatim. Expansion is single-pass so a
 * game name containing "%firmware%" is never re-expanded. Pure C, no I/O.
 */
#ifndef ORBISRPC_TEMPLATE_H
#define ORBISRPC_TEMPLATE_H

#include <stddef.h>

typedef struct {
    const char *name;
    const char *title_id;
    const char *firmware;
    const char *version;
    const char *platform;
} template_vars_t;

/* Expand tmpl into out (always NUL-terminated when cap > 0). Returns the
 * number of bytes written, excluding the NUL. Safe on NULL/empty inputs. */
size_t template_expand(const char *tmpl, const template_vars_t *vars,
                       char *out, size_t cap);

#endif /* ORBISRPC_TEMPLATE_H */
