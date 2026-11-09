/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Signed application package format.
 *
 *   +----------------------------+  offset 0
 *   | struct mcui_pkg_header   |  fixed size, little-endian, includes manifest
 *   +----------------------------+  header.elf_offset
 *   | ARM64 ELF (LLEXT object)   |
 *   +----------------------------+  header.assets_offset
 *   | static assets (optional)   |
 *   +----------------------------+
 *
 * content_hash = SHA-512(elf || assets)
 * signature    = Ed25519(key, header[0 .. offsetof(signature)))
 *
 * Because the manifest and the content hash are inside the signed region,
 * any change to the manifest, the ELF or the assets invalidates the
 * signature.  The package is verified in full before a single byte of it is
 * handed to the ELF loader.
 */
#ifndef MCUI_PKG_H_
#define MCUI_PKG_H_

#include <stdint.h>
#include <stddef.h>
#include <cluster/abi.h>
#include <errno.h>

/* Not every libc defines these; the values match Linux. */
#ifndef ENOKEY
#define ENOKEY 126
#endif
#ifndef EILSEQ
#define EILSEQ 84
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MCUI_PKG_MAGIC "MCUIPKG1"
#define MCUI_PKG_FORMAT_VERSION 1
#define MCUI_PKG_KEY_ID_LEN 8
#define MCUI_PKG_HASH_LEN 64
#define MCUI_PKG_SIG_LEN 64
#define MCUI_PKG_PUBKEY_LEN 32

/* Restart policy flags in the manifest */
#define MCUI_RESTART_ALWAYS     0  /* restart with backoff after any exit */
#define MCUI_RESTART_ON_FAULT   1  /* restart only after a fault; clean exit stays down */
#define MCUI_RESTART_NEVER      2

struct mcui_pkg_manifest {
	char app_id[CLUSTER_APP_ID_MAX];
	uint32_t version[3];
	uint32_t abi_major;
	uint32_t abi_minor;
	uint32_t heap_bytes;        /* app-private heap requested */
	uint32_t stack_bytes;       /* stack for the main thread and each extra thread */
	uint32_t max_threads;       /* including the main thread */
	uint32_t surface_bytes;     /* display surface (0 => none) */
	uint32_t gpu_mem_bytes;
	uint32_t gpu_max_contexts;
	uint64_t capabilities;      /* MCUI_CAP_* */
	char entry[32];             /* entry symbol name, normally CLUSTER_ENTRY_SYMBOL */
	uint32_t restart_policy;    /* MCUI_RESTART_* */
	uint32_t reserved[7];
} __attribute__((packed));

struct mcui_pkg_header {
	char magic[8];
	uint32_t format_version;
	uint32_t header_size;       /* sizeof(struct mcui_pkg_header) */
	uint32_t elf_offset;
	uint32_t elf_size;
	uint32_t assets_offset;
	uint32_t assets_size;
	uint8_t key_id[MCUI_PKG_KEY_ID_LEN];   /* first 8 bytes of SHA-512(public key) */
	struct mcui_pkg_manifest manifest;
	uint8_t content_hash[MCUI_PKG_HASH_LEN];
	uint8_t signature[MCUI_PKG_SIG_LEN];
} __attribute__((packed));

#define MCUI_PKG_SIGNED_LEN (offsetof(struct mcui_pkg_header, signature))

struct mcui_trusted_key {
	const char *name;
	uint8_t key_id[MCUI_PKG_KEY_ID_LEN];
	uint8_t pubkey[MCUI_PKG_PUBKEY_LEN];
};

/* Result of a successful verification: views into the caller's buffer. */
struct mcui_pkg_view {
	const struct mcui_pkg_header *hdr;
	const uint8_t *elf;
	size_t elf_size;
	const uint8_t *assets;
	size_t assets_size;
	const struct mcui_trusted_key *key;
};

/*
 * Verify a package image.
 *
 * Returns 0 on success, or:
 *  -EBADMSG  malformed header / sizes
 *  -ENOKEY   key id not in the trusted set
 *  -EACCES   signature does not verify
 *  -EILSEQ   content hash mismatch (ELF/assets modified)
 */
int mcui_pkg_verify(const uint8_t *buf, size_t len,
		      const struct mcui_trusted_key *keys, size_t nkeys,
		      struct mcui_pkg_view *out);

/* Parse only; no cryptographic checks. Useful for "inspect" tooling. */
int mcui_pkg_parse(const uint8_t *buf, size_t len, struct mcui_pkg_view *out);

/* ABI compatibility check between the running platform and a manifest. */
int mcui_pkg_check_abi(const struct mcui_pkg_manifest *m);

/* Compute key id from a raw public key. */
void mcui_pkg_key_id(const uint8_t pubkey[MCUI_PKG_PUBKEY_LEN],
		       uint8_t key_id[MCUI_PKG_KEY_ID_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* MCUI_PKG_H_ */
