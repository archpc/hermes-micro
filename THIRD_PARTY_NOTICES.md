# Third-Party Notices

This project builds against or references the following third-party components:

- **Mbed TLS 3.6.8** (`third_party/mbedtls`, fetched on demand via `make fetch-mbedtls`, SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`)
  - License: Dual-licensed under `Apache-2.0 OR GPL-2.0-or-later`.
  - Upstream: https://github.com/Mbed-TLS/mbedtls
  - This project uses Mbed TLS under the Apache-2.0 option.

- **libogc 3.2.1** (provided by the pinned `devkitpro/devkitppc` build container)
  - License: Zlib-style license with BSD-3-Clause components.
  - Upstream: https://github.com/devkitPro/libogc

- **libfat-ogc 2.1.0** (provided by the pinned `devkitpro/devkitppc` build container)
  - License: BSD-3-Clause.
  - Upstream: https://github.com/devkitPro/libfat

- **devkitPPC / GCC 16.2.0 / newlib** (build-time cross-compiler toolchain)
  - License: GCC is `GPL-3.0-or-later` with the GCC Runtime Library Exception 3.1; newlib is BSD-licensed.
  - Upstream: https://devkitpro.org/

- **Public CA Root Certificates** (`include/hm_openrouter_roots.h`)
  - `GTS Root R4` (Google Trust Services LLC, SHA-256 `71:CC:A5:39:1F:9E:79:4B:04:80:25:30:B3:63:E1:21:DA:8A:30:43:BB:26:66:2F:EA:4D:CA:7F:C9:51:A4:BD`)
  - `ISRG Root X1` (Internet Security Research Group, SHA-256 `96:BC:EC:06:26:49:76:F3:74:60:77:9A:CF:28:C5:A7:CF:E8:A3:C0:AA:E1:1A:8F:FC:EE:05:C0:BD:DF:08:C6`)
  - Extracted from the macOS system trust store (`/etc/ssl/cert.pem`).

No GPLv2-only networking libraries (such as `libwiisocket`) are linked.
