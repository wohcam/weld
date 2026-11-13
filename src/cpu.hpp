#pragma once

namespace weld::detail {

// The x86-64 features weld's specialised builds use, read once; all false on other processors.
struct CpuFeatures {
	bool avx2 = false; // only where the system also saves the YMM registers
	bool fma = false;
	bool bmi1 = false;
	bool bmi2 = false;
	bool lzcnt = false;
};

const CpuFeatures &cpu_features() noexcept;

} // namespace weld::detail
