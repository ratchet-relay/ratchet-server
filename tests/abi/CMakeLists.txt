# SPDX-License-Identifier: AGPL-3.0-only

set(ext_variants
	GOOD
	BAD_ABI
	NO_INIT
	INIT_FAILS
	SINK_LOGS
	OTHER
	BAD_NAME
	NO_NAME
	REJECT
	VETO
	LEADER
	SCOPED
	LATE_A
	LATE_B
	SETTINGS
	SETTINGS_REQ
	SETTINGS_TABLE
	FILES
	COMMANDS
	BLOCK
	VALIDATE
	VALIDATE_B
	GROUPS
	THREADS
	CELLS
	CHECK)

foreach(variant IN LISTS ext_variants)
	string(TOLOWER ${variant} lower)
	add_library(ext_test_${lower} MODULE ext_test_module.c)
	target_include_directories(ext_test_${lower} PRIVATE ${PROJECT_SOURCE_DIR}/include)
	set_target_properties(ext_test_${lower} PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden)

	if(NOT variant STREQUAL "GOOD")
		target_compile_definitions(ext_test_${lower} PRIVATE VARIANT_${variant})
	endif()
endforeach()

add_executable(test_ext test_ext.c)
target_link_libraries(test_ext PRIVATE rr_abi rr_testcommon)
target_compile_definitions(test_ext PRIVATE
	EXT_GOOD="$<TARGET_FILE:ext_test_good>"
	EXT_BAD_ABI="$<TARGET_FILE:ext_test_bad_abi>"
	EXT_NO_INIT="$<TARGET_FILE:ext_test_no_init>"
	EXT_INIT_FAILS="$<TARGET_FILE:ext_test_init_fails>"
	EXT_SINK_LOGS="$<TARGET_FILE:ext_test_sink_logs>"
	EXT_OTHER="$<TARGET_FILE:ext_test_other>"
	EXT_BAD_NAME="$<TARGET_FILE:ext_test_bad_name>"
	EXT_NO_NAME="$<TARGET_FILE:ext_test_no_name>"
	EXT_REJECT="$<TARGET_FILE:ext_test_reject>"
	EXT_LEADER="$<TARGET_FILE:ext_test_leader>"
	EXT_SCOPED="$<TARGET_FILE:ext_test_scoped>"
	EXT_LATE_A="$<TARGET_FILE:ext_test_late_a>"
	EXT_LATE_B="$<TARGET_FILE:ext_test_late_b>"
	EXT_SETTINGS="$<TARGET_FILE:ext_test_settings>"
	EXT_SETTINGS_REQ="$<TARGET_FILE:ext_test_settings_req>"
	EXT_SETTINGS_TABLE="$<TARGET_FILE:ext_test_settings_table>"
	EXT_FILES="$<TARGET_FILE:ext_test_files>"
	EXT_COMMANDS="$<TARGET_FILE:ext_test_commands>"
	EXT_VALIDATE="$<TARGET_FILE:ext_test_validate>"
	EXT_VALIDATE_B="$<TARGET_FILE:ext_test_validate_b>"
	EXT_GROUPS="$<TARGET_FILE:ext_test_groups>"
	EXT_THREADS="$<TARGET_FILE:ext_test_threads>"
	EXT_CELLS="$<TARGET_FILE:ext_test_cells>"
	EXT_CHECK="$<TARGET_FILE:ext_test_check>")
add_dependencies(test_ext
	ext_test_good ext_test_bad_abi ext_test_no_init ext_test_init_fails ext_test_sink_logs
	ext_test_other ext_test_bad_name ext_test_no_name ext_test_reject ext_test_veto ext_test_leader
	ext_test_late_a ext_test_late_b ext_test_scoped
	ext_test_settings ext_test_settings_req ext_test_settings_table ext_test_files ext_test_commands
	ext_test_validate ext_test_validate_b ext_test_groups ext_test_threads ext_test_cells ext_test_check)
add_test(NAME abi COMMAND test_ext)

rr_apply_quarantine()
