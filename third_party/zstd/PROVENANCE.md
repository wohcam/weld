# Vendored zstd Decoder Provenance

- **Upstream project**: [facebook/zstd](https://github.com/facebook/zstd)
- **Version**: `v1.6.0` (`ZSTD_VERSION_NUMBER == 10600`)
- **Licence**: BSD-3-Clause (see `LICENSE` in this directory; upstream is dual-licensed BSD-3-Clause / GPL-2.0)
- **Files included**: `zstd.h`, `zstd_errors.h`, `common/` (shared headers, entropy/error sources), and `decompress/` (decoder sources), unmodified from the `v1.6.0` release archive.
- **Purpose**: Compiled a second time with BMI2/LZCNT flags (and AVX2 on MSVC) via `src/format/zstd_bmi2.cpp` with symbol renaming (`src/format/zstd_bmi2_names.hpp`) for runtime-dispatched decompression on x86-64 CPUs that support BMI2.
- **Updating**: When the vcpkg `zstd` port advances, replace the vendored sources from the matching upstream release, regenerate `src/format/zstd_bmi2_names.hpp` by running `python third_party/zstd/names.py`, and update the `static_assert(ZSTD_VERSION_NUMBER == ...)` check in `src/format/zstd_decoder.cpp`.
