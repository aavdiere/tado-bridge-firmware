/* The commit the image is built from (#59). See build_id.h. */
#include "build_id.h"

#include "build_id_gen.h" /* <build>/generated, cmake/build_id.cmake */

_Static_assert(sizeof BUILD_ID_GEN == BUILD_ID_LEN + 1u, "cmake/build_id.cmake: 7 hex digits");

const char        build_id[BUILD_ID_LEN + 1u] = BUILD_ID_GEN;
const bool        build_id_dirty              = BUILD_ID_GEN_DIRTY != 0;
const char *const build_id_from               = BUILD_ID_GEN_FROM;
