#include "lz4accel.h"
#include <asm/cputype.h>

/*
 * CFI-safe wrappers: static + noinline, file-local only (not in lz4accel.h).
 * lz4_decompress_asm_fn[] stores these addresses, never raw asm symbols.
 */
static noinline int f2fs_lz4_decompress_asm_wrap(uint8_t **dst_ptr,
						uint8_t *dst_begin,
						uint8_t *dst_end,
						const uint8_t **src_ptr,
						const uint8_t *src_end, bool dip)
{
	return f2fs_lz4_decompress_asm_impl(dst_ptr, dst_begin, dst_end,
						src_ptr, src_end, dip);
}

static noinline int f2fs_lz4_decompress_asm_noprfm_wrap(uint8_t **dst_ptr,
							uint8_t *dst_begin,
							uint8_t *dst_end,
							const uint8_t **src_ptr,
							const uint8_t *src_end,
							bool dip)
{
	return f2fs_lz4_decompress_asm_noprfm_impl(dst_ptr, dst_begin,
						dst_end, src_ptr, src_end,dip);
}

int lz4_decompress_asm_select(uint8_t **dst_ptr, uint8_t *dst_begin,
			      uint8_t *dst_end, const uint8_t **src_ptr,
			      const uint8_t *src_end, bool dip) {
	const unsigned i = smp_processor_id();

	switch(read_cpuid_part_number()) {
	case ARM_CPU_PART_CORTEX_A53:
		lz4_decompress_asm_fn[i] = f2fs_lz4_decompress_asm_noprfm_wrap;
		return f2fs_lz4_decompress_asm_noprfm_wrap(dst_ptr, dst_begin,
							dst_end, src_ptr, src_end, dip);
	}
	lz4_decompress_asm_fn[i] = f2fs_lz4_decompress_asm_wrap;
	return f2fs_lz4_decompress_asm_wrap(dst_ptr, dst_begin, dst_end,
					    src_ptr, src_end, dip);
}

int (*lz4_decompress_asm_fn[NR_CPUS])(uint8_t **dst_ptr, uint8_t *dst_begin,
	uint8_t *dst_end, const uint8_t **src_ptr,
	const uint8_t *src_end, bool dip)
__read_mostly = {
	[0 ... NR_CPUS-1]  = lz4_decompress_asm_select,
};

