#include "core/cpu.hpp"

#if WELD_CPU_X86_64
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#endif

namespace weld::detail {
namespace {

#if WELD_CPU_X86_64
struct Registers {
	std::uint32_t eax = 0;
	std::uint32_t ebx = 0;
	std::uint32_t ecx = 0;
	std::uint32_t edx = 0;
};

Registers cpuid(std::uint32_t leaf) noexcept
{
	Registers registers;
#ifdef _MSC_VER
	int info[4]{};
	__cpuidex(info, static_cast<int>(leaf), 0);
	registers = {static_cast<std::uint32_t>(info[0]), static_cast<std::uint32_t>(info[1]),
		     static_cast<std::uint32_t>(info[2]), static_cast<std::uint32_t>(info[3])};
#else
	__cpuid_count(leaf, 0, registers.eax, registers.ebx, registers.ecx, registers.edx);
#endif
	return registers;
}

std::uint64_t xcr0() noexcept
{
#if defined(_MSC_VER) && !defined(__clang__)
	return _xgetbv(0);
#else
	std::uint32_t low = 0;
	std::uint32_t high = 0;
	__asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
	return (std::uint64_t{high} << 32U) | low;
#endif
}

bool bit(std::uint32_t value, unsigned index) noexcept
{
	return ((value >> index) & 1U) != 0;
}

// AVX2 and FMA need the CPU's flags and a system that saves the YMM registers (XCR0 bits 1 and 2).
CpuFeatures read_features() noexcept
{
	CpuFeatures features;
	if (cpuid(0).eax < 7) {
		return features;
	}
	const Registers leaf1 = cpuid(1);
	const Registers leaf7 = cpuid(7);
	constexpr std::uint64_t kYmmState = 6;
	const bool ymm = bit(leaf1.ecx, 27) && bit(leaf1.ecx, 28) && (xcr0() & kYmmState) == kYmmState;
	features.avx2 = ymm && bit(leaf7.ebx, 5);
	features.fma = ymm && bit(leaf1.ecx, 12);
	features.bmi1 = bit(leaf7.ebx, 3);
	features.bmi2 = bit(leaf7.ebx, 8);
	features.lzcnt = cpuid(0x80000000U).eax >= 0x80000001U && bit(cpuid(0x80000001U).ecx, 5);
	return features;
}
#endif

} // namespace

const CpuFeatures &cpu_features() noexcept
{
#if WELD_CPU_X86_64
	static const CpuFeatures kFeatures = read_features();
#else
	static const CpuFeatures kFeatures;
#endif
	return kFeatures;
}

} // namespace weld::detail
