/* SPDX-License-Identifier: Apache-2.0 */
/* package format and signature verification tests */
#include <zephyr/ztest.h>
#include <mcui/pkg.h>
#include <string.h>

static const uint8_t good[] = {
#include "fx_good.inc"
};
static const uint8_t bad_signature[] = {
#include "fx_bad_signature.inc"
};
static const uint8_t bad_elf[] = {
#include "fx_bad_elf.inc"
};
static const uint8_t bad_manifest[] = {
#include "fx_bad_manifest.inc"
};
static const uint8_t bad_key[] = {
#include "fx_bad_key.inc"
};
static const struct mcui_trusted_key keys[] = {
#include "fx_key.inc"
};

ZTEST(pkg, test_layout_matches_tool)
{
	zassert_equal(sizeof(struct mcui_pkg_manifest), 148);
	zassert_equal(sizeof(struct mcui_pkg_header), 316);
	zassert_equal(MCUI_PKG_SIGNED_LEN, 252);
}

ZTEST(pkg, test_good_verifies)
{
	struct mcui_pkg_view v;

	zassert_equal(mcui_pkg_verify(good, sizeof(good), keys, 1, &v), 0);
	zassert_equal(strcmp(v.hdr->manifest.app_id, "fx"), 0);
	zassert_equal(v.hdr->manifest.version[1], 2);
	zassert_equal(v.hdr->manifest.capabilities, CLUSTER_CAP_LOG);
	zassert_equal(v.elf_size, sizeof(good) - sizeof(struct mcui_pkg_header));
	zassert_equal(mcui_pkg_check_abi(&v.hdr->manifest), 0);
	zassert_equal(v.key, &keys[0]);
}

ZTEST(pkg, test_tampered_rejected)
{
	struct mcui_pkg_view v;

	zassert_equal(mcui_pkg_verify(bad_signature, sizeof(bad_signature), keys, 1, &v), -EACCES);
	zassert_equal(mcui_pkg_verify(bad_manifest, sizeof(bad_manifest), keys, 1, &v), -EACCES);
	zassert_equal(mcui_pkg_verify(bad_elf, sizeof(bad_elf), keys, 1, &v), -EILSEQ);
	zassert_equal(mcui_pkg_verify(bad_key, sizeof(bad_key), keys, 1, &v), -ENOKEY);
	zassert_equal(mcui_pkg_verify(good, sizeof(good), keys, 0, &v), -ENOKEY);
}

ZTEST(pkg, test_malformed_rejected)
{
	struct mcui_pkg_view v;
	uint8_t buf[sizeof(good)];

	zassert_equal(mcui_pkg_verify(good, 100, keys, 1, &v), -EBADMSG);
	memcpy(buf, good, sizeof(buf));
	buf[0] ^= 1;
	zassert_equal(mcui_pkg_verify(buf, sizeof(buf), keys, 1, &v), -EBADMSG);
	memcpy(buf, good, sizeof(buf));
	struct mcui_pkg_header *h = (struct mcui_pkg_header *)buf;

	h->elf_size = 1 << 30;
	zassert_equal(mcui_pkg_verify(buf, sizeof(buf), keys, 1, &v), -EBADMSG);
}

ZTEST(pkg, test_abi_check)
{
	struct mcui_pkg_manifest m = {.abi_major = CLUSTER_ABI_MAJOR, .abi_minor = CLUSTER_ABI_MINOR};

	zassert_equal(mcui_pkg_check_abi(&m), 0);
	m.abi_minor = CLUSTER_ABI_MINOR + 1;
	zassert_equal(mcui_pkg_check_abi(&m), -ENOTSUP);
	m.abi_minor = 0;
	m.abi_major = CLUSTER_ABI_MAJOR + 1;
	zassert_equal(mcui_pkg_check_abi(&m), -ENOTSUP);
}

ZTEST_SUITE(pkg, NULL, NULL, NULL, NULL, NULL);
