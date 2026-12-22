/* sfo.h - PARAM.SFO TITLE extractor and on-console appmeta lookup. */
#ifndef SFO_H
#define SFO_H
#include <stddef.h>

/* Returns 0 and writes the TITLE on success, -1 otherwise. Never reads
 * past buf+n. */
int sfo_title(const unsigned char *buf, size_t n, char *out, size_t cap);

/* Read TITLE from the installed app's param.sfo on the console:
 * /system_data/priv/appmeta/<title_id>/param.sfo, then
 * /user/appmeta/<title_id>/param.sfo. Returns 0 on success, -1 otherwise.
 * This names every installed app (retail, homebrew, tools) with no network
 * and no community list. Host builds read the same absolute path only when
 * it exists (harmless miss), so tests can point fixtures through sfo_title. */
int sfo_appmeta_title(const char *title_id, char *out, size_t cap);
#endif
