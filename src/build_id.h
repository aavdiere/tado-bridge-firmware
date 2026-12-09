#ifndef BUILD_ID_H
#define BUILD_ID_H

/* The commit the image is built from (#59): its first BUILD_ID_LEN hex
 * digits, lower case, for the fw/state report's TLV 0x0210 (src/report.h)
 * and the boot log. Made at every build by cmake/build_id.cmake: from git,
 * or from cmake/commit.txt in a `git archive` export, or "0000000" if
 * neither tells. */
#include <stdbool.h>

#define BUILD_ID_LEN 7u

extern const char build_id[BUILD_ID_LEN + 1u]; /* NUL terminated */
/* A tracked file differed from the commit (git only; never part of build_id). */
extern const bool build_id_dirty;
/* "git", "archive" or "none". */
extern const char *const build_id_from;

#endif
