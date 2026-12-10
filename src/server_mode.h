#ifndef SERVER_MODE_H
#define SERVER_MODE_H

/* Server mode (P8.1 stage 1, #45; docs/direct-cloud-plan.md): the CMake
 * option SERVER_MODE passes SERVER_MODE_TADO to every application source,
 * 0 for tanoclo (the default), 1 for tado's cloud directly. In tado mode
 * CMake fixes NET_SERVER_HOST and NET_SERVER_PORT to ingress.tado.com:443
 * and builds in tado's root CA as the one trust anchor (cmake/CMakeLists.txt).
 *
 * Code that differs by mode tests `#if SERVER_MODE_TADO`, so that the
 * default (tanoclo) image is the same as before the option existed, except
 * for what the owner chose for both modes since (the downlink filter of
 * src/members.h, owner decision 2026-12-10). */

#ifndef SERVER_MODE_TADO
#error "SERVER_MODE_TADO comes from the build (cmake/CMakeLists.txt, SERVER_MODE)"
#endif
#if SERVER_MODE_TADO != 0 && SERVER_MODE_TADO != 1
#error "SERVER_MODE_TADO must be 0 (tanoclo) or 1 (tado)"
#endif

#endif
