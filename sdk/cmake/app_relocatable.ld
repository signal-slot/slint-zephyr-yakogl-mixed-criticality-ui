/* SPDX-License-Identifier: Apache-2.0
 *
 * Partial-link script for application packages: folds the per-function and
 * per-object sections emitted by Rust/LLVM into the four regions the LLEXT
 * loader expects, and drops unwind/debug data.
 */
SECTIONS
{
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.* .data.rel.ro .data.rel.ro.*) }
	.data : { *(.data .data.*) }
	.bss : { *(.bss .bss.* COMMON) }
	/DISCARD/ : { *(.eh_frame*) *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note.GNU-stack) *(.debug*) *(.init_array*) *(.fini_array*) *(.llvmbc) *(.llvmcmd) }
}
