/* updater.h - release check + verified daemon self-update.
 *
 * Check-only mode (auto_update_install=0) fetches the latest release JSON and
 * notifies. Install mode (auto_update_install=1) additionally downloads the
 * allowlisted orbisRPC.elf release asset over GitHub TLS, verifies its size,
 * ELF header and the release API's sha256 digest, backs up the current
 * payloads, then atomically replaces /data/payloads/orbisrpcooked and
 * /data/payloads/orbisRPC.elf. Safe mode disables installing; a failed tag
 * is remembered so the daemon never loops downloading it. */
#ifndef UPDATER_H
#define UPDATER_H
#include <stddef.h>

/* Compare dotted versions ("0.4.0" vs "v0.10.1", leading v ok):
 * >0 a newer, <0 b newer, 0 equal. Host-testable. */
int updater_cmp(const char *a, const char *b);

/* Check the latest GitHub release for a newer version tag and report it. */
int updater_check_notify(char *newer_out, size_t newer_cap);

/* Pure validators (host-testable):
 *   updater_verify_elf: size in sane range, ELF64 ET_DYN x86-64, and
 *                       expected sha256 digest ("sha256:<64 hex>").
 *   updater_pick_elf_asset: parse a release JSON body and select the
 *                       orbisRPC.elf asset with an https GitHub URL, size and
 *                       sha256 digest. */
typedef struct {
    char tag[40];
    char url[512];
    char digest[96];
    unsigned long long size;
} updater_release_t;
int updater_verify_elf(const void *data, size_t len,
                       unsigned long long expect_size, const char *digest);
int updater_pick_elf_asset(const char *json, size_t len, updater_release_t *out);

/* Fetch latest release; if newer, download + verify + stage/replace payloads.
 * Returns 1 when an update was installed (daemon should restart), 0 when
 * already current, -1 on any failure or refusal. Never fatal to the daemon. */
int updater_check_install(char *newer_out, size_t newer_cap,
                          char *err_out, size_t err_cap);
#endif
