# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_crypto test_crypto.c)
target_link_libraries(test_crypto PRIVATE rr_crypto)
add_test(NAME crypto COMMAND test_crypto)

rr_apply_quarantine()
