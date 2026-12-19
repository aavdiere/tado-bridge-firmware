# Third-party notices

tado-bridge.bin and tado-bridge-boot.bin statically link the components below. The project's own code is MIT (`LICENSE`, `LICENSES/MIT-tado-bridge-firmware.txt`). Versions are the submodule commits of the release tag (`git submodule status`). Licence texts are copied verbatim from each component's own licence file into `LICENSES/`.

| Component | Version (commit) | Upstream | SPDX | Text |
| :--- | :--- | :--- | :--- | :--- |
| mbedTLS | 3.6.7 (`068ff080b369`) | https://github.com/Mbed-TLS/mbedtls | Apache-2.0 | `LICENSES/Apache-2.0.txt` |
| lwIP | 2.2.1 (`77dcd25a7250`) | https://github.com/lwip-tcpip/lwip | BSD-3-Clause | `LICENSES/BSD-3-Clause.txt` |
| FreeRTOS kernel | V11.1.0 (`dbf70559b27d`) | https://github.com/FreeRTOS/FreeRTOS-Kernel | MIT | `LICENSES/MIT-FreeRTOS.txt` |
| libopencm3 | v0.8.0-202-g10cfbd76 (`10cfbd765269`) | https://github.com/libopencm3/libopencm3 | LGPL-3.0-or-later | `LICENSES/LGPL-3.0-or-later.txt`, `LICENSES/GPL-3.0-or-later.txt` |
| freedo-derived code | n/a (ported to C) | [freedo](https://github.com/CappyT/freedo) | Apache-2.0 | `LICENSES/Apache-2.0.txt` |

## mbedTLS

Dual-licensed Apache-2.0 OR GPL-2.0-or-later; we use it under Apache-2.0. Copyright The Mbed TLS Contributors. The submodule has no NOTICE file. Only `library/` sources listed in `cmake/CMakeLists.txt` are built; `3rdparty/` is not.

## lwIP

Copyright (c) 2001-2004 Swedish Institute of Computer Science. All rights reserved. The full notice and disclaimer (BSD-3-Clause, from lwIP's `COPYING`):

    Copyright (c) 2001, 2002 Swedish Institute of Computer Science.
    All rights reserved.
    
    Redistribution and use in source and binary forms, with or without modification,
    are permitted provided that the following conditions are met:
    
    1. Redistributions of source code must retain the above copyright notice,
       this list of conditions and the following disclaimer.
    2. Redistributions in binary form must reproduce the above copyright notice,
       this list of conditions and the following disclaimer in the documentation
       and/or other materials provided with the distribution.
    3. The name of the author may not be used to endorse or promote products
       derived from this software without specific prior written permission.
    
    THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
    WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
    MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
    SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
    EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
    OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
    INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
    CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
    IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
    OF SUCH DAMAGE.
    

## FreeRTOS kernel

Copyright (C) Amazon.com, Inc. or its affiliates. All Rights Reserved. MIT licence.

## libopencm3

Copyright by the libopencm3 contributors (per-file headers). LGPL-3.0-or-later; the LGPL-3.0 refers to the GPL-3.0, whose text is included. Corresponding source: this public repository at the release tag plus the libopencm3 submodule commit above (`git clone --recurse-submodules`, then `git checkout <tag>`). You can rebuild the firmware with a modified libopencm3 (replace `vendor/libopencm3`) and relink it by running `make`.

## freedo-derived code

Ported from freedo (Go and Arduino sources) to C. Apache-2.0, with changes noted in each file header. Derived files: `src/ccm.c`, `src/mac.c`, `src/lowpan.c`, `src/pair.c`, `src/icmp6.c`, `src/zone.c`, `src/extui.c`, `src/csl.c`, `src/relay.c` (each carries a "freedo contributors" header) plus their headers. freedo's NOTICE, verbatim:

    freedo
    Copyright 2026 The freedo contributors
    
    This product is licensed under the Apache License, Version 2.0. See LICENSE.
    
    freedo is not affiliated with, endorsed by or sponsored by tado.
    tado is a trademark of its owner. This project uses the name only to describe
    which devices it works with.
    
    The PCB footprints and symbols under hardware/radio/lib derive from EasyEDA and
    LCSC libraries and from Espressif libraries. Their terms are the terms of those
    sources and are not set by this notice.
