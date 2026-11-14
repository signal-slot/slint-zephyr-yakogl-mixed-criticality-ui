/* SPDX-License-Identifier: Apache-2.0 */
/*
 * What arch/arm/mach-imx/spl_imx_romapi.c needs from U-Boot, on the host:
 * the types, the configuration of verdin-imx8mp_defconfig, and declarations
 * of what main.c supplies (the ROM, the FIT loader, the stamps).
 */
#ifndef ROMSTREAM_H
#define ROMSTREAM_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <libfdt.h>
#include <linux/kconfig.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef unsigned long ulong;

/* verdin-imx8mp_defconfig */
#define CONFIG_SPL_BUILD 1
#define CONFIG_SPL_LOAD_FIT 1
#define CONFIG_SPL_IMX_ROMAPI_LOADADDR 0x48000000UL
#define CONFIG_SYS_MMCSD_RAW_MODE_U_BOOT_SECTOR 0x300
#define ARCH_DMA_MINALIGN 64

#define DECLARE_GLOBAL_DATA_PTR
#define __weak __attribute__((weak))
#define __section(s)
#define debug(...) do { } while (0)
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((__typeof__(x))(a) - 1))
#define roundup(x, y) ((((x) + ((y) - 1)) / (y)) * (y))
#undef puts
#define puts(s) fputs(s, stdout) /* U-Boot's puts() adds no newline */

/* the copies the SPL makes, counted by main.c */
void *counted_memcpy(void *d, const void *s, size_t n);
#define memcpy(d, s, n) counted_memcpy(d, s, n)

void hang(void) __attribute__((noreturn));

/* asm/mach-imx/sys_proto.h */
#define ROM_API_OKAY 0xF0
#define QUERY_BT_DEV 2
#define QUERY_PAGE_SZ 3
#define QUERY_IVT_OFF 4
#define QUERY_BT_STAGE 5
#define QUERY_IMG_OFF 6
enum { BT_DEV_TYPE_MMC = 2, BT_DEV_TYPE_USB = 0xE };
enum { BT_STAGE_PRIMARY = 0x6, BT_STAGE_SECONDARY = 0x9, BT_STAGE_RECOVERY = 0xa, BT_STAGE_USB = 0x5 };
u32 rom_api_download_image(u8 *dest, u32 offset, u32 size);
u32 rom_api_query_boot_infor(u32 info_type, u32 *info);

/* image.h, spl.h */
struct legacy_img_hdr {
	u32 ih_magic;
	u8 rest[60];
};
static inline u32 image_get_magic(const struct legacy_img_hdr *h)
{
	return fdt32_to_cpu(h->ih_magic);
}
#define IMAGE_FORMAT_FIT 2
/* As boot/image-board.c with U-Boot's fdt_check_header(): the magic, the
 * versions and a total size that holds a header. (The host's newer libfdt
 * also wants the address 8-aligned, which U-Boot's does not.) */
static inline int genimg_get_format(const void *p)
{
	const struct fdt_header *h = p;

	return fdt32_to_cpu(h->magic) == FDT_MAGIC && fdt32_to_cpu(h->version) >= 2u &&
	       fdt32_to_cpu(h->last_comp_version) <= 17u &&
	       fdt32_to_cpu(h->totalsize) >= sizeof(*h) ? IMAGE_FORMAT_FIT : 0;
}
static inline int fit_get_size(const void *fit)
{
	return fdt_totalsize(fit);
}
struct spl_image_info;
struct spl_boot_device;
struct spl_load_info {
	ulong (*read)(struct spl_load_info *load, ulong sector, ulong count, void *buf);
	void *priv;
	u32 bl_len;
};
static inline void spl_set_bl_len(struct spl_load_info *info, u32 bl_len)
{
	info->bl_len = bl_len;
}
int spl_load_simple_fit(struct spl_image_info *spl_image, struct spl_load_info *info, ulong offset, void *fit);

/* imx_container.h: SPL_LOAD_IMX_CONTAINER is off; the calls only have to compile */
struct container_hdr {
	u8 version, length_lsb, length_msb, tag;
};
static inline bool valid_container_hdr(struct container_hdr *c)
{
	(void)c;
	return false;
}
static inline int get_container_size(ulong addr, u16 *header_length)
{
	(void)addr;
	(void)header_length;
	return -1;
}
static inline int spl_load_imx_container(struct spl_image_info *spl_image, struct spl_load_info *info,
					 ulong sector)
{
	(void)spl_image;
	(void)info;
	(void)sector;
	return -1;
}

#endif
