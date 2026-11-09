/* SPDX-License-Identifier: Apache-2.0 */
/* trusted package signing keys (public keys only) */
#include "supervisor.h"

const struct mcui_trusted_key mcui_trusted_keys[] = {
#include "trusted_keys.inc"
};
const size_t mcui_trusted_keys_count = ARRAY_SIZE(mcui_trusted_keys);
