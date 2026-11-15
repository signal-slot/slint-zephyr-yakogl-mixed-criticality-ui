/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The SPL's stream loader on the host: the patched U-Boot source file
 * arch/arm/mach-imx/spl_imx_romapi.c, compiled as it is (-DROMAPI_C), against
 * a ROM that streams a boot image file the way the i.MX8MP Boot ROM streams
 * the eMMC boot partition or the USB download (SDPS): whole pages, in order,
 * never the same byte twice.
 *
 *   romstream IMAGE STREAM_START PAGESIZE EXPECT [emmc|usb|usb-warm]
 *
 * STREAM_START is the image offset of the first byte the SPL gets (where the
 * ROM stopped after loading the SPL itself). EXPECT is "direct", "copy" or
 * "refuse": whether the firmware payload must have been streamed to its load
 * address, copied there, or the SPL must have stopped in hang().
 *
 * The last argument says what the ROM reports as the boot device: the eMMC
 * boot partition (the default), or USB, where the ROM reports a page size of
 * 1 (upstream U-Boot, commit ac33a7976a56: "->pagesize==1" in "the USB
 * download case"), so PAGESIZE is 1 there. "usb-warm" also leaves in the
 * stream buffer what an earlier attempt downloaded there, as a retry after a
 * watchdog reset finds it: DDR keeps its content over that reset.
 *
 * Every destination the SPL gives the ROM must be aligned to ROM_DEST_ALIGN:
 * the least-aligned destination the copying loader gives the ROM (the
 * stream buffer's end behind the firmware payload, 0x...060), which is what
 * the board has run over USB and from eMMC. A byte-aligned destination is
 * what the first direct load did over USB.
 *
 * The memory the SPL writes is real memory at the board's addresses (the
 * OCRAM page of BL31, DDR from 0x40000000), mapped here. After the load the
 * three images are compared with the file, and nothing may have been written
 * outside what the SPL is entitled to.
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "romstream.h"
#include <yk_spl.h>

#define FIT_OFFSET 0x58000u
#define DDR_BASE 0x40000000UL
#define DDR_SIZE 0x0A000000UL /* up to 0x4A000000: the loader's RAM and the stream buffer */
#define OCRAM_BASE 0x00900000UL
#define OCRAM_SIZE 0x00100000UL
#define ROM_DEST_ALIGN 32u

static u8 *img;
static size_t img_len;
static size_t rom_pos;
static u32 rom_page;
static unsigned int rom_calls, rom_bad, rom_unaligned;
static ulong rom_first_unaligned;
static bool rom_usb;
static size_t rom_bytes;
static size_t copied_to_ddr; /* bytes the SPL copied to below the stream buffer */
static jmp_buf hung;
static u32 stamps[256][2];
static unsigned int nstamps;

void yk_spl_stamp(u32 id, u32 arg)
{
	if (nstamps < 256u) {
		stamps[nstamps][0] = id;
		stamps[nstamps][1] = arg;
		nstamps++;
	}
}
void yk_spl_boot_info(u32 a, u32 b, u32 c, u32 d)
{
	(void)a;
	(void)b;
	(void)c;
	(void)d;
}

void *counted_memcpy(void *d, const void *s, size_t n)
{
	if ((ulong)d < CONFIG_SPL_IMX_ROMAPI_LOADADDR) {
		copied_to_ddr += n;
	}
	return memmove(d, s, n);
}

void hang(void)
{
	longjmp(hung, 1);
}

/* The ROM: the next `size` bytes of the stream, whole pages only. */
u32 rom_api_download_image(u8 *dest, u32 offset, u32 size)
{
	(void)offset;
	rom_calls++;
	if (size == 0u || size % rom_page != 0u) {
		rom_bad++;
		return 0;
	}
	if ((ulong)dest % ROM_DEST_ALIGN != 0u) {
		if (rom_unaligned++ == 0u) {
			rom_first_unaligned = (ulong)dest;
		}
	}
	for (u32 i = 0; i < size; i++) {
		dest[i] = rom_pos + i < img_len ? img[rom_pos + i] : 0u;
	}
	rom_pos += size;
	rom_bytes += size;
	return ROM_API_OKAY;
}

u32 rom_api_query_boot_infor(u32 info_type, u32 *info)
{
	switch (info_type) {
	case QUERY_BT_DEV:
		/* eMMC boot partition: a stream; USB: always one */
		*info = rom_usb ? (u32)BT_DEV_TYPE_USB << 16 : (BT_DEV_TYPE_MMC << 16) | 1u;
		break;
	case QUERY_PAGE_SZ:
		*info = rom_page;
		break;
	case QUERY_BT_STAGE:
		*info = rom_usb ? BT_STAGE_USB : BT_STAGE_PRIMARY;
		break;
	default:
		*info = 0;
		break;
	}
	return ROM_API_OKAY;
}

/* What the SPL loaded, for the checks after it. */
static struct {
	const char *name;
	ulong load;
	u32 pos, size;
} loaded[4];
static unsigned int nloaded;

/*
 * common/spl/spl_fit.c in small: the firmware of the first configuration,
 * its devicetree behind it, then the loadables; each read to its load
 * address rounded up to ARCH_DMA_MINALIGN and moved down if that differs
 * (load_simple_fit(): external data, no compression).
 */
static int load_one(struct spl_load_info *info, ulong offset, const void *fit, const char *name, ulong deflt,
		    ulong *load_out, u32 *size_out)
{
	const int images = fdt_path_offset(fit, "/images");
	const int node = fdt_subnode_offset(fit, images, name);
	const fdt32_t *pos, *size, *load;
	ulong addr;
	void *dst;

	if (node < 0) {
		return -1;
	}
	pos = fdt_getprop(fit, node, "data-position", NULL);
	size = fdt_getprop(fit, node, "data-size", NULL);
	load = fdt_getprop(fit, node, "load", NULL);
	if (pos == NULL || size == NULL) {
		return -1;
	}
	addr = load != NULL ? fdt32_to_cpu(*load) : deflt;
	dst = (void *)ALIGN(addr, ARCH_DMA_MINALIGN);
	if (info->read(info, offset + fdt32_to_cpu(*pos), fdt32_to_cpu(*size), dst) < fdt32_to_cpu(*size)) {
		return -1;
	}
	if (dst != (void *)addr) {
		memmove((void *)addr, dst, fdt32_to_cpu(*size));
	}
	loaded[nloaded].name = name;
	loaded[nloaded].load = addr;
	loaded[nloaded].pos = fdt32_to_cpu(*pos);
	loaded[nloaded].size = fdt32_to_cpu(*size);
	nloaded++;
	if (load_out != NULL) {
		*load_out = addr;
		*size_out = fdt32_to_cpu(*size);
	}
	return 0;
}

int spl_load_simple_fit(struct spl_image_info *spl_image, struct spl_load_info *info, ulong offset, void *fit)
{
	const int confs = fdt_path_offset(fit, "/configurations");
	const int conf = fdt_first_subnode(fit, confs);
	const char *fw = fdt_getprop(fit, conf, "firmware", NULL);
	const char *dt = fdt_getprop(fit, conf, "fdt", NULL);
	const char *more = fdt_getprop(fit, conf, "loadables", NULL);
	ulong load = 0;
	u32 size = 0;

	(void)spl_image;
	if (fw == NULL || load_one(info, offset, fit, fw, 0, &load, &size) != 0) {
		return -1;
	}
	if (dt != NULL && load_one(info, offset, fit, dt, load + size, NULL, NULL) != 0) {
		return -1;
	}
	if (more != NULL && load_one(info, offset, fit, more, 0, NULL, NULL) != 0) {
		return -1;
	}
	return 0;
}

#include ROMAPI_C

static void *map_at(ulong addr, size_t len)
{
	void *p = mmap((void *)addr, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);

	return p == MAP_FAILED || p != (void *)addr ? NULL : p;
}

int main(int argc, char **argv)
{
	const char *expect;
	const char *mode = argc > 5 ? argv[5] : "emmc";
	volatile unsigned int direct = 0;
	FILE *f;
	int rc;

	if (argc != 5 && argc != 6) {
		fprintf(stderr, "usage: romstream IMAGE STREAM_START PAGESIZE direct|copy|refuse [emmc|usb|usb-warm]\n");
		return 2;
	}
	rom_usb = strncmp(mode, "usb", 3) == 0;
	rom_pos = strtoul(argv[2], NULL, 0);
	rom_page = (u32)strtoul(argv[3], NULL, 0);
	expect = argv[4];
	f = fopen(argv[1], "rb");
	if (f == NULL) {
		perror(argv[1]);
		return 2;
	}
	fseek(f, 0, SEEK_END);
	img_len = (size_t)ftell(f);
	rewind(f);
	img = malloc(img_len);
	if (img == NULL || fread(img, 1, img_len, f) != img_len) {
		return 2;
	}
	fclose(f);
	if (map_at(DDR_BASE, DDR_SIZE) == NULL || map_at(OCRAM_BASE, OCRAM_SIZE) == NULL) {
		printf("romstream: SKIP: this host does not give the board's addresses to a process\n");
		return 77;
	}
	/* A pattern where the SPL must not write: the DDR below the loader. */
	memset((void *)DDR_BASE, 0xA5, 0x200000);
	if (strcmp(mode, "usb-warm") == 0) {
		/* the stream buffer as the attempt before this one left it */
		const size_t n = img_len - rom_pos;

		memcpy((void *)CONFIG_SPL_IMX_ROMAPI_LOADADDR, img + rom_pos,
		       n < DDR_BASE + DDR_SIZE - CONFIG_SPL_IMX_ROMAPI_LOADADDR ?
		       n : DDR_BASE + DDR_SIZE - CONFIG_SPL_IMX_ROMAPI_LOADADDR);
	}

	if (setjmp(hung) != 0) {
		printf("  the SPL stopped in hang() after %u ROM calls\n", rom_calls);
		return strcmp(expect, "refuse") == 0 ? 0 : 1;
	}
	rc = board_return_to_bootrom(NULL, NULL);
	for (unsigned int i = 0; i < nstamps; i++) {
		if (stamps[i][0] == YK_SPL_DIRECT) {
			direct = stamps[i][1];
		}
	}
	printf("  rc %d; ROM: %u calls, %zu bytes from image 0x%lx on, %u calls not in whole pages; "
	       "copied to load addresses: %zu bytes; direct load: %s\n",
	       rc, rom_calls, rom_bytes, strtoul(argv[2], NULL, 0), rom_bad, copied_to_ddr,
	       direct == 1u ? "taken" : direct == 2u ? "head differs, copied" :
	       direct == 3u ? "not applicable, copied" : "not tried");
	if (rc != 0 || rom_bad != 0u || nloaded != 3u) {
		printf("  FAIL: the load did not complete\n");
		return 1;
	}
	if (rom_unaligned != 0u) {
		printf("  FAIL: %u ROM downloads to destinations not %u-byte aligned, the first to 0x%lx\n",
		       rom_unaligned, ROM_DEST_ALIGN, rom_first_unaligned);
		return 1;
	}
	for (unsigned int i = 0; i < nloaded; i++) {
		const int same = memcmp((void *)loaded[i].load, img + FIT_OFFSET + loaded[i].pos, loaded[i].size) == 0;

		printf("  %-6s 0x%06x bytes at 0x%08lx: %s\n", loaded[i].name, loaded[i].size, loaded[i].load,
		       same ? "as in the image" : "DIFFERS");
		if (!same) {
			return 1;
		}
	}
	for (ulong a = DDR_BASE; a < DDR_BASE + 0x200000; a++) {
		if (*(u8 *)a != 0xA5u) {
			printf("  FAIL: the SPL wrote at 0x%lx, below the loader\n", a);
			return 1;
		}
	}
	if (strcmp(expect, "direct") == 0 ? direct != 1u : strcmp(expect, "copy") == 0 ? direct == 1u : 1) {
		printf("  FAIL: expected %s\n", expect);
		return 1;
	}
	/* A direct load copies one page and the bytes behind the payload,
	 * besides the two small images. */
	if (direct == 1u && copied_to_ddr > 0x40000u) {
		printf("  FAIL: %zu bytes were copied on a direct load\n", copied_to_ddr);
		return 1;
	}
	return 0;
}
