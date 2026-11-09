/* SPDX-License-Identifier: Apache-2.0 */
/* libFuzzer harness for the package parser/verifier */
#include <stdint.h>
#include <stddef.h>
#include <mcui/pkg.h>

static const struct mcui_trusted_key keys[] = {
#include "key.inc"
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct mcui_pkg_view v;

	(void)mcui_pkg_parse(data, size, &v);
	if (mcui_pkg_verify(data, size, keys, 1, &v) == 0) {
		/* a verified package must have consistent views */
		if (v.elf < data || v.elf + v.elf_size > data + size) {
			__builtin_trap();
		}
	}
	return 0;
}
