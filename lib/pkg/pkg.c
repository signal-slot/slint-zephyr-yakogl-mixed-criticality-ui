/* SPDX-License-Identifier: Apache-2.0 */

#include <mcui/pkg.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include "monocypher.h"
#include "monocypher-ed25519.h"

static bool cstr_terminated(const char *s, size_t max)
{
	for (size_t i = 0; i < max; i++) {
		if (s[i] == '\0') {
			return true;
		}
	}
	return false;
}

int mcui_pkg_parse(const uint8_t *buf, size_t len, struct mcui_pkg_view *out)
{
	const struct mcui_pkg_header *h = (const struct mcui_pkg_header *)buf;

	if (buf == NULL || out == NULL || len < sizeof(*h)) {
		return -EBADMSG;
	}
	if (memcmp(h->magic, MCUI_PKG_MAGIC, sizeof(h->magic)) != 0) {
		return -EBADMSG;
	}
	if (h->format_version != MCUI_PKG_FORMAT_VERSION || h->header_size != sizeof(*h)) {
		return -EBADMSG;
	}
	if (h->elf_size == 0 || h->elf_offset < h->header_size ||
	    h->elf_offset > len || h->elf_size > len - h->elf_offset) {
		return -EBADMSG;
	}
	if (h->assets_offset < h->elf_offset + h->elf_size ||
	    h->assets_offset > len || h->assets_size > len - h->assets_offset) {
		return -EBADMSG;
	}
	if (!cstr_terminated(h->manifest.app_id, sizeof(h->manifest.app_id)) ||
	    h->manifest.app_id[0] == '\0' ||
	    !cstr_terminated(h->manifest.entry, sizeof(h->manifest.entry))) {
		return -EBADMSG;
	}
	if (h->manifest.max_threads == 0 || h->manifest.stack_bytes < 1024) {
		return -EBADMSG;
	}

	out->hdr = h;
	out->elf = buf + h->elf_offset;
	out->elf_size = h->elf_size;
	out->assets = buf + h->assets_offset;
	out->assets_size = h->assets_size;
	out->key = NULL;
	return 0;
}

void mcui_pkg_key_id(const uint8_t pubkey[MCUI_PKG_PUBKEY_LEN],
		       uint8_t key_id[MCUI_PKG_KEY_ID_LEN])
{
	uint8_t hash[64];

	crypto_sha512(hash, pubkey, MCUI_PKG_PUBKEY_LEN);
	memcpy(key_id, hash, MCUI_PKG_KEY_ID_LEN);
	crypto_wipe(hash, sizeof(hash));
}

int mcui_pkg_verify(const uint8_t *buf, size_t len,
		      const struct mcui_trusted_key *keys, size_t nkeys,
		      struct mcui_pkg_view *out)
{
	int rc = mcui_pkg_parse(buf, len, out);

	if (rc != 0) {
		return rc;
	}

	const struct mcui_pkg_header *h = out->hdr;
	const struct mcui_trusted_key *key = NULL;

	for (size_t i = 0; i < nkeys; i++) {
		if (memcmp(keys[i].key_id, h->key_id, MCUI_PKG_KEY_ID_LEN) == 0) {
			key = &keys[i];
			break;
		}
	}
	if (key == NULL) {
		return -ENOKEY;
	}

	/* Signature covers everything in the header before the signature field,
	 * i.e. sizes, key id, manifest and content hash.
	 */
	if (crypto_ed25519_check(h->signature, key->pubkey, buf, MCUI_PKG_SIGNED_LEN) != 0) {
		return -EACCES;
	}

	crypto_sha512_ctx ctx;
	uint8_t hash[64];

	crypto_sha512_init(&ctx);
	crypto_sha512_update(&ctx, out->elf, out->elf_size);
	crypto_sha512_update(&ctx, out->assets, out->assets_size);
	crypto_sha512_final(&ctx, hash);

	if (crypto_verify64(hash, h->content_hash) != 0) {
		return -EILSEQ;
	}

	out->key = key;
	return 0;
}

int mcui_pkg_check_abi(const struct mcui_pkg_manifest *m)
{
	if (m->abi_major != CLUSTER_ABI_MAJOR) {
		return -ENOTSUP;
	}
	if (m->abi_minor > CLUSTER_ABI_MINOR) {
		return -ENOTSUP;
	}
	return 0;
}
