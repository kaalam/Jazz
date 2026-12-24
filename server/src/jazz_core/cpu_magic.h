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


#include "src/jazz_core/base_api.h"

#include <stddef.h>

#if (defined(__i386__) || defined(__x86_64__)) && (defined(__GNUC__) || defined(__clang__))
#define JAZZ_CPU_MAGIC_X86
#include <immintrin.h>
#endif

#if defined(JAZZ_CPU_MAGIC_X86) && defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#define JAZZ_CPU_MAGIC_BF16
#endif

#if defined(JAZZ_CPU_MAGIC_BF16) && defined(__linux__) && defined(__x86_64__)
#define JAZZ_CPU_MAGIC_AMX
#endif


#ifndef INCLUDED_JAZZ_CORE_CPU_MAGIC
#define INCLUDED_JAZZ_CORE_CPU_MAGIC


namespace jazz_core
{

//TODO: Refactor 1: Check for everything already in the parallel project in terms of dot products.
//TODO: Refactor 3: Add an "understandable" set of tests for every hardware option (similar to the other project).

/** \brief Dispatch for dot products of embeddings whose length is a positive multiple of 512.

	Resolve a kernel once for the index dimension and reuse it for each comparison. Both pointers
	must address at least N elements. BF16 pointers contain native bfloat16 bits in Jazz's ff_fp16
	storage. All kernels accumulate in FP32, and different instruction sets can round differently.
*/
class CpuMagic {

	public:

		/** \brief Kernel that reads two FP32 vectors and returns their dot product in FP32.
		*/
		using Float32DotProduct = float (*)(const float *, const float *) noexcept;

		/** \brief Kernel that reads two vectors of native BF16 bits and returns their dot product in FP32.
		*/
		using BFloat16DotProduct = float (*)(const jazz_elements::ff_fp16 *, const jazz_elements::ff_fp16 *) noexcept;

		/** \brief Select a dot product kernel for FP32 vectors.

			\tparam N Number of elements in each vector, a positive multiple of 512.
			\return Function pointer to the selected kernel, with a scalar fallback.
		*/
		template <size_t N>
		static Float32DotProduct get_float32() noexcept {
#if defined JAZZ_CPU_MAGIC_X86
			switch (float32_backend()) {
				case Backend::Avx512:
					return dot_avx512<N>;

				case Backend::AvxFma:
					return dot_avx_fma<N>;

				case Backend::Avx:
					return dot_avx<N>;

				default:
					break;
			}
#endif
			return dot_scalar<N>;
		}

		/** \brief Select a dot product kernel for native BF16 vectors.

			The first call may request AMX tile data permission for the process.

			\tparam N Number of elements in each vector, a positive multiple of 512.
			\return Function pointer to the selected kernel, or nullptr if a BF16 kernel is unavailable.
		*/
		template <size_t N>
		static BFloat16DotProduct get_bf16() noexcept {
#if defined JAZZ_CPU_MAGIC_BF16
			switch (bf16_backend()) {
				case Backend::Avx512Bf16:
					return dot_avx512_bf16<N>;

#if defined JAZZ_CPU_MAGIC_AMX
				case Backend::AmxBf16:
					return dot_amx_bf16<N>;
#endif
				default:
					break;
			}
#endif
			return nullptr;
		}

#ifndef CATCH_TEST
	private:
#endif

		/** \brief Available implementations for dot product dispatch.
		*/
		enum class Backend {
			Scalar,		///< Scalar FP32 kernel.
			Avx,		///< FP32 kernel with AVX multiply and add instructions.
			AvxFma,		///< FP32 kernel with AVX fused multiply-add instructions.
			Avx512,		///< FP32 kernel with AVX-512 Foundation instructions.
			Avx512Bf16,	///< BF16 kernel with AVX-512 BF16 instructions.
			AmxBf16,	///< BF16 kernel with AMX tile instructions.
			Unavailable	///< No usable kernel for the requested precision.
		};

		/** \brief CPU capabilities checked against the operating system's enabled register state.
		*/
		struct Features {
			bool avx = false;			///< AVX instructions and register state are available.
			bool fma = false;			///< Fused multiply-add instructions are available when AVX is usable.
			bool avx512f = false;		///< AVX-512 Foundation instructions and register state are available.
			bool avx512_bf16 = false;	///< AVX-512 BF16 instructions are available with AVX-512 register state.
			bool amx_bf16 = false;		///< AMX BF16 instructions and tile state are supported. Process permission is checked separately.
		};

		/** \brief Detect CPU capabilities and operating system register support on first use.
			\return Reference to the cached features, valid for the lifetime of the program.
		*/
		static const Features &cpu_features() noexcept;

		/** \brief Request Linux AMX tile data permission for the process once and cache the result.
			\return True if permission was granted, false if the request is unsupported or failed.
		*/
		static bool amx_permission() noexcept;

		/** \brief Select the FP32 implementation for the supplied capabilities.
			\param features CPU capabilities and enabled register state.
			\return AVX-512 if usable, then AVX with FMA, AVX, or the scalar fallback in that order.
		*/
		static Backend select_float32(const Features &features) noexcept;

		/** \brief Select the BF16 implementation for the supplied capabilities and permission.
			\param features CPU capabilities and enabled register state.
			\param amx_allowed Whether the process has permission to use AMX tile data.
			\return AVX-512 BF16 if usable, AMX BF16 if supported and permitted, or Backend::Unavailable.
		*/
		static Backend select_bf16(const Features &features, bool amx_allowed) noexcept;

		/** \brief Select and cache the FP32 implementation for the current host on first use.
			\return Selected FP32 backend, including the scalar fallback.
		*/
		static Backend float32_backend() noexcept;

		/** \brief Select and cache the BF16 implementation for the current host on first use.

			Requests AMX tile data permission if AMX BF16 is supported and AVX-512 BF16 is unavailable.

			\return Selected BF16 backend, or Backend::Unavailable if no kernel is usable.
		*/
		static Backend bf16_backend() noexcept;

		/** \brief Compute the FP32 dot product using scalar arithmetic.
			\tparam N Number of elements to process, a multiple of four.
			\param v1 First vector with at least N readable elements.
			\param v2 Second vector with at least N readable elements.
			\return Dot product accumulated in FP32.
		*/
		template <size_t N>
		static float dot_scalar(const float *v1, const float *v2) noexcept {
			float acc0 = 0.0f, acc1 = 0.0f, acc2 = 0.0f, acc3 = 0.0f;

			for (size_t i = 0; i < N; i += 4) {
				acc0 += v1[i]   * v2[i];
				acc1 += v1[i+1] * v2[i+1];
				acc2 += v1[i+2] * v2[i+2];
				acc3 += v1[i+3] * v2[i+3];
			}

			return (acc0 + acc1) + (acc2 + acc3);
		}

#if defined JAZZ_CPU_MAGIC_X86
		template <size_t N>
		static float sum_lanes(float (&lanes)[N]) noexcept {
			// Reduce in a tree to keep the final additions off a single dependency chain.
			for (size_t stride = N/2; stride != 0; stride /= 2)
				for (size_t i = 0; i < stride; ++i)
					lanes[i] += lanes[i + stride];

			return lanes[0];
		}

		template <size_t N>
		__attribute__((target("avx")))
		static float dot_avx(const float *v1, const float *v2) noexcept {
			__m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
			__m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();

			for (size_t i = 0; i < N; i += 32) {
				acc0 = _mm256_add_ps(acc0, _mm256_mul_ps(_mm256_loadu_ps(v1 + i),      _mm256_loadu_ps(v2 + i)));
				acc1 = _mm256_add_ps(acc1, _mm256_mul_ps(_mm256_loadu_ps(v1 + i +  8), _mm256_loadu_ps(v2 + i +  8)));
				acc2 = _mm256_add_ps(acc2, _mm256_mul_ps(_mm256_loadu_ps(v1 + i + 16), _mm256_loadu_ps(v2 + i + 16)));
				acc3 = _mm256_add_ps(acc3, _mm256_mul_ps(_mm256_loadu_ps(v1 + i + 24), _mm256_loadu_ps(v2 + i + 24)));
			}

			float lanes[8];
			_mm256_storeu_ps(lanes, _mm256_add_ps(_mm256_add_ps(acc0, acc1), _mm256_add_ps(acc2, acc3)));

			return sum_lanes(lanes);
		}

		template <size_t N>
		__attribute__((target("avx,fma")))
		static float dot_avx_fma(const float *v1, const float *v2) noexcept {
			__m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
			__m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();

			for (size_t i = 0; i < N; i += 32) {
				acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(v1 + i),      _mm256_loadu_ps(v2 + i),      acc0);
				acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(v1 + i +  8), _mm256_loadu_ps(v2 + i +  8), acc1);
				acc2 = _mm256_fmadd_ps(_mm256_loadu_ps(v1 + i + 16), _mm256_loadu_ps(v2 + i + 16), acc2);
				acc3 = _mm256_fmadd_ps(_mm256_loadu_ps(v1 + i + 24), _mm256_loadu_ps(v2 + i + 24), acc3);
			}

			float lanes[8];
			_mm256_storeu_ps(lanes, _mm256_add_ps(_mm256_add_ps(acc0, acc1), _mm256_add_ps(acc2, acc3)));

			return sum_lanes(lanes);
		}

		template <size_t N>
		__attribute__((target("avx512f")))
		static float dot_avx512(const float *v1, const float *v2) noexcept {
			__m512 acc0 = _mm512_setzero_ps(), acc1 = _mm512_setzero_ps();
			__m512 acc2 = _mm512_setzero_ps(), acc3 = _mm512_setzero_ps();

			for (size_t i = 0; i < N; i += 64) {
				acc0 = _mm512_fmadd_ps(_mm512_loadu_ps(v1 + i),      _mm512_loadu_ps(v2 + i),      acc0);
				acc1 = _mm512_fmadd_ps(_mm512_loadu_ps(v1 + i + 16), _mm512_loadu_ps(v2 + i + 16), acc1);
				acc2 = _mm512_fmadd_ps(_mm512_loadu_ps(v1 + i + 32), _mm512_loadu_ps(v2 + i + 32), acc2);
				acc3 = _mm512_fmadd_ps(_mm512_loadu_ps(v1 + i + 48), _mm512_loadu_ps(v2 + i + 48), acc3);
			}

			float lanes[16];
			_mm512_storeu_ps(lanes, _mm512_add_ps(_mm512_add_ps(acc0, acc1), _mm512_add_ps(acc2, acc3)));

			return sum_lanes(lanes);
		}
#endif

#if defined JAZZ_CPU_MAGIC_BF16
		template <size_t N>
		__attribute__((target("avx512f,avx512bf16")))
		static float dot_avx512_bf16(const jazz_elements::ff_fp16 *v1, const jazz_elements::ff_fp16 *v2) noexcept {
			__m512 acc0 = _mm512_setzero_ps(), acc1 = _mm512_setzero_ps();
			__m512 acc2 = _mm512_setzero_ps(), acc3 = _mm512_setzero_ps();

			for (size_t i = 0; i < N; i += 128) {
				acc0 = _mm512_dpbf16_ps(acc0, (__m512bh) _mm512_loadu_si512(v1 + i),      (__m512bh) _mm512_loadu_si512(v2 + i));
				acc1 = _mm512_dpbf16_ps(acc1, (__m512bh) _mm512_loadu_si512(v1 + i + 32), (__m512bh) _mm512_loadu_si512(v2 + i + 32));
				acc2 = _mm512_dpbf16_ps(acc2, (__m512bh) _mm512_loadu_si512(v1 + i + 64), (__m512bh) _mm512_loadu_si512(v2 + i + 64));
				acc3 = _mm512_dpbf16_ps(acc3, (__m512bh) _mm512_loadu_si512(v1 + i + 96), (__m512bh) _mm512_loadu_si512(v2 + i + 96));
			}

			float lanes[16];
			_mm512_storeu_ps(lanes, _mm512_add_ps(_mm512_add_ps(acc0, acc1), _mm512_add_ps(acc2, acc3)));

			return sum_lanes(lanes);
		}
#endif

#if defined JAZZ_CPU_MAGIC_AMX
		struct alignas(64) TileConfig {
			uint8_t palette_id;
			uint8_t start_row;
			uint8_t reserved_0[14];
			uint16_t bytes_per_row[8];
			uint8_t reserved_1[16];
			uint8_t rows[8];
			uint8_t reserved_2[8];
		};

		static_assert(sizeof(TileConfig) == 64 && offsetof(TileConfig, bytes_per_row) == 16 && offsetof(TileConfig, rows) == 48,
					  "Invalid AMX tile configuration layout");

		template <size_t N>
		__attribute__((target("amx-tile,amx-bf16")))
		static float dot_amx_bf16(const jazz_elements::ff_fp16 *v1, const jazz_elements::ff_fp16 *v2) noexcept {
			// A is one row of 32 BF16 elements. B is one column represented as 16 BF16 pairs.
			// Both tiles can load directly from the input buffers, and C is a single FP32 cell.
			static constexpr TileConfig config = {1, 0, {}, {4, 64, 4}, {}, {1, 1, 16}, {}};

			// GCC's tile load intrinsic does not describe the input buffers to the compiler.
			__asm__ volatile ("" ::: "memory");
			_tile_loadconfig(&config);
			_tile_zero(0);

			for (size_t i = 0; i < N; i += 32) {
				_tile_loadd(1, v1 + i, 64);
				_tile_loadd(2, v2 + i, 4);
				_tile_dpbf16ps(0, 1, 2);
			}

			float result;
			_tile_stored(0, &result, sizeof(result));
			_tile_release();

			return result;
		}
#endif
};

} // namespace jazz_core


#endif // ifndef INCLUDED_JAZZ_CORE_CPU_MAGIC
