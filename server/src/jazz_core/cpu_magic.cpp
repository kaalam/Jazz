/* Jazz (c) 2018-2026 kaalam.ai (The Authors of Jazz), using (under the same license):

	1. Biomodelling - The AATBlockQueue class (c) Jacques Basaldúa, 2009-2012 licensed
	  exclusively for the use in the Jazz server software.

	  Copyright 2009-2012 Jacques Basaldúa

	2. BBVA - Jazz: A lightweight analytical web server for data-driven applications.

      Copyright 2016-2017 Banco Bilbao Vizcaya Argentaria, S.A.

      This product includes software developed at

      BBVA (https://www.bbva.com/)

	3. LMDB, Copyright 2011-2017 Howard Chu, Symas Corp. All rights reserved.

	  Licensed under http://www.OpenLDAP.org/license.html


	  Licensed under the Apache License, Version 2.0 (the "License");
	you may not use this file except in compliance with the License.
	You may obtain a copy of the License at

	  http://www.apache.org/licenses/LICENSE-2.0

	  Unless required by applicable law or agreed to in writing, software
	distributed under the License is distributed on an "AS IS" BASIS,
	WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
	See the License for the specific language governing permissions and
	limitations under the License.
*/


#include "src/jazz_core/cpu_magic.h"

#if defined JAZZ_CPU_MAGIC_X86
#include <cpuid.h>
#endif

#if defined JAZZ_CPU_MAGIC_AMX
#include <asm/prctl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif


namespace jazz_core
{

const CpuMagic::Features &CpuMagic::cpu_features() noexcept {
	static const Features detected = [] {
		Features features;

#if defined JAZZ_CPU_MAGIC_X86
		constexpr uint64_t AVX_STATE = 0x06;				// XMM and YMM state
		constexpr uint64_t AVX512_STATE = 0xe6;			// Also opmask and the ZMM extension
		unsigned eax, ebx, ecx, edx;

		if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & bit_AVX) || !(ecx & bit_OSXSAVE))
			return features;

		// Execute XGETBV only after CPUID confirms the OS has enabled it.
		unsigned xcr0_lo, xcr0_hi;
		__asm__ volatile ("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
		const uint64_t xcr0 = (uint64_t{xcr0_hi} << 32) | xcr0_lo;

		if ((xcr0 & AVX_STATE) != AVX_STATE)
			return features;

		features.avx = true;
		features.fma = (ecx & bit_FMA) != 0;

		if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
			return features;

		features.avx512f = (ebx & bit_AVX512F) != 0 && (xcr0 & AVX512_STATE) == AVX512_STATE;

#if defined JAZZ_CPU_MAGIC_AMX
		constexpr uint64_t AMX_STATE = (uint64_t{1} << 17) | (uint64_t{1} << 18);
		constexpr unsigned AMX_BF16_AND_TILE = (1u << 22) | (1u << 24);

		features.amx_bf16 = (edx & AMX_BF16_AND_TILE) == AMX_BF16_AND_TILE && (xcr0 & AMX_STATE) == AMX_STATE;
#endif
#if defined JAZZ_CPU_MAGIC_BF16
		if (features.avx512f && eax >= 1) {
			__cpuid_count(7, 1, eax, ebx, ecx, edx);
			features.avx512_bf16 = (eax & (1u << 5)) != 0;
		}
#endif
#endif

		return features;
	}();

	return detected;
}


bool CpuMagic::amx_permission() noexcept {
#if defined(JAZZ_CPU_MAGIC_AMX) && defined(ARCH_GET_XCOMP_SUPP) && defined(ARCH_REQ_XCOMP_PERM) && defined(SYS_arch_prctl)
	// Linux grants AMX permission per process. Request it only when selecting an AMX kernel.
	static const bool allowed = [] {
		constexpr unsigned long TILE_DATA_FEATURE = 18;
		constexpr uint64_t TILE_STATE = (uint64_t{1} << 17) | (uint64_t{1} << TILE_DATA_FEATURE);
		const int saved_errno = errno;
		uint64_t features = 0;

		const bool granted = syscall(SYS_arch_prctl, ARCH_GET_XCOMP_SUPP, &features) == 0 &&
							 (features & TILE_STATE) == TILE_STATE &&
							 syscall(SYS_arch_prctl, ARCH_REQ_XCOMP_PERM, TILE_DATA_FEATURE) == 0;

		errno = saved_errno;
		return granted;
	}();

	return allowed;
#else
	return false;
#endif
}


CpuMagic::Backend CpuMagic::select_float32(const Features &features) noexcept {
	if (features.avx512f)
		return Backend::Avx512;

	if (features.avx)
		return features.fma ? Backend::AvxFma : Backend::Avx;

	return Backend::Scalar;
}


CpuMagic::Backend CpuMagic::select_bf16(const Features &features, bool amx_allowed) noexcept {
	// For a single pair of raw embeddings, prefer direct vector loads without tile setup.
	if (features.avx512_bf16)
		return Backend::Avx512Bf16;

	if (features.amx_bf16 && amx_allowed)
		return Backend::AmxBf16;

	return Backend::Unavailable;
}


CpuMagic::Backend CpuMagic::float32_backend() noexcept {
	static const Backend selected = select_float32(cpu_features());

	return selected;
}


CpuMagic::Backend CpuMagic::bf16_backend() noexcept {
	static const Backend selected = [] {
		const Features &features = cpu_features();
		const bool amx_allowed = !features.avx512_bf16 && features.amx_bf16 && amx_permission();

		return select_bf16(features, amx_allowed);
	}();

	return selected;
}

} // namespace jazz_core


#if defined CATCH_TEST
#include "src/jazz_core/tests/test_cpu_magic.ctest"
#endif
