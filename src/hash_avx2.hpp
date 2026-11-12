#pragma once

// hash_avx2.cpp is built for AVX2, so it must not instantiate inline functions or templates: the linker could keep
// its copy for code that runs on CPUs without AVX2.
namespace weld::detail {

// XXH3-128 built for AVX2; call only when the CPU and the system support it.
void xxh3_128_update_avx2(void *state, const void *data, decltype(sizeof(int)) size) noexcept;
void xxh3_128_avx2(const void *data, decltype(sizeof(int)) size, void *canonical) noexcept;

} // namespace weld::detail
