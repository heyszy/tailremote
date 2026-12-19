#ifndef TAILREMOTE_TAR_UNPACK_H
#define TAILREMOTE_TAR_UNPACK_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Strictly extract a USTAR/PAX/GNU tar archive in memory into stageDir.
 * Rejects absolute paths, traversal, reserved DOS names, control/illegal chars,
 * and non-file/non-directory entry types.
 * Returns 1 on success, 0 on error (setting *winErrOut when a Win32 I/O call fails).
 */
int TrTarExtractStrict(const uint8_t *data, size_t size, const wchar_t *stageDir, DWORD *winErrOut);

#ifdef __cplusplus
}
#endif

#endif /* TAILREMOTE_TAR_UNPACK_H */
