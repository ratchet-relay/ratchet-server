# SPDX-License-Identifier: Apache-2.0

add_library(rr_crypto STATIC
	crypto_aead.c
	crypto_kek.c
	crypto_node_id.c
	crypto_random.c
	crypto_seal.c
	crypto_sha256.c
	crypto_wrap.c)

target_link_libraries(rr_crypto PUBLIC rr_core rr_platform OpenSSL::Crypto)
