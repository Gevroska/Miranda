cmake_minimum_required(VERSION 3.20)

if(NOT IS_ABSOLUTE "${SETUP_EXECUTABLE}" OR NOT EXISTS "${SETUP_EXECUTABLE}" OR
   NOT IS_ABSOLUTE "${TEST_DIRECTORY}" OR NOT IS_DIRECTORY "${TEST_DIRECTORY}")
    message(FATAL_ERROR "The setup executable and test directory must be available.")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef suffix)
set(FIXTURE "${TEST_DIRECTORY}/migration-preview-test-${suffix}")
set(CWD "${FIXTURE}/separate working directory")
file(MAKE_DIRECTORY "${CWD}")

set(SETTINGS "${FIXTURE}/réglages 漢字.conf")
set(APPS "${FIXTURE}/applications 🎮.json")
set(SUNSHINE_APPS "${FIXTURE}/Sunshine applications.json")
set(CHANGED_SETTINGS "${FIXTURE}/changed settings.conf")
set(CHANGED_APPS "${FIXTURE}/changed applications.json")
set(MALFORMED "${FIXTURE}/malformed source.json")
set(OVERSIZED "${FIXTURE}/oversized source.conf")
set(NOISY "${FIXTURE}/many diagnostics.conf")
set(NOISY_APPS "${FIXTURE}/many application diagnostics.json")
set(REJECTED_NOISY_APPS "${FIXTURE}/invalid after many application diagnostics.json")
set(MALFORMED_SETTINGS "${FIXTURE}/malformed source.conf")

file(WRITE "${SETTINGS}" [=[keyboard = false
sunshine_name = REDACTED_HOST_VALUE
pkey = C:\REDACTED_PRIVATE_PATH\pairing-key.pem
file_apps = C:\REDACTED_PRIVATE_PATH\custom-apps.json
REDACTED_UNKNOWN_SETTING = REDACTED_SETTING_VALUE
]=])
file(WRITE "${APPS}" [=[
{"version":2,"env":{"SECRET":"REDACTED_ENVIRONMENT_VALUE"},"apps":[
  {"name":"REDACTED_APP_NAME","uuid":"4b0095b4-8c70-401a-b14f-407fb9cccdc8",
   "cmd":"echo REDACTED_COMMAND_VALUE %APOLLO_APP_NAME%",
   "image-path":"C:\\REDACTED_ASSET_PATH\\cover.png","allow-client-commands":true,
   "C:\\REDACTED_FIELD_PATH\\credential.txt":"REDACTED_JSON_VALUE",
   "\u001b[31mREDACTED_CONTROL_FIELD":"REDACTED_JSON_VALUE"}
]}
]=])
file(WRITE "${SUNSHINE_APPS}" [=[{"env":{},"apps":[{"name":"REDACTED_SUNSHINE_NAME"}]}]=])
file(WRITE "${CHANGED_SETTINGS}" "keyboard = true\n")
file(WRITE "${CHANGED_APPS}" [=[{"apps":[{"name":"REDACTED_CHANGED_NAME"}]}]=])
file(WRITE "${MALFORMED}" [=[{"apps":[],"apps":[],"secret":"REDACTED_MALFORMED_VALUE"}]=])
string(REPEAT "a" 4194305 padding)
file(WRITE "${OVERSIZED}" "${padding}")
unset(padding)
string(REPEAT "REDACTED_NOISY_KEY = REDACTED_NOISY_VALUE\n" 105 repeated_setting)
file(WRITE "${NOISY}" "${repeated_setting}")
file(WRITE "${MALFORMED_SETTINGS}" "REDACTED_MALFORMED_SETTING\n")
string(REPEAT [=[{"name":"Example","REDACTED_UNKNOWN_APP_FIELD":true},]=] 105 warning_rows)
file(WRITE "${NOISY_APPS}" "{\"apps\":[${warning_rows}{\"name\":\"Final\"}]}")
file(WRITE "${REJECTED_NOISY_APPS}" "{\"apps\":[${warning_rows}{\"name\":42}]}")
file(SHA256 "${SETTINGS}" settings_before)
file(SHA256 "${APPS}" apps_before)

# Run the actual helper and validate its public status envelope.
function(invoke name expected_code expected_status expected_coverage)
    execute_process(
        COMMAND "${SETUP_EXECUTABLE}" ${ARGN}
        WORKING_DIRECTORY "${CWD}"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE response
        ERROR_VARIABLE errors
        ENCODING UTF-8
        TIMEOUT 20
    )
    if(NOT "${code}" STREQUAL "${expected_code}" OR NOT "${errors}" STREQUAL "")
        message(FATAL_ERROR "${name} returned an unexpected exit status or stderr.")
    endif()
    string(JSON status GET "${response}" status)
    string(JSON schema GET "${response}" schema)
    string(JSON operation GET "${response}" operation)
    string(JSON coverage GET "${response}" coverage)
    if(NOT status STREQUAL expected_status OR NOT coverage STREQUAL expected_coverage OR
       NOT schema EQUAL 1 OR NOT operation STREQUAL "migration-preview")
        message(FATAL_ERROR "${name} returned an unexpected status envelope.")
    endif()
    string(JSON selected LENGTH "${response}" selected)
    if((coverage STREQUAL "complete" AND NOT selected EQUAL 2) OR
       (coverage STREQUAL "partial" AND NOT selected EQUAL 1) OR
       (coverage STREQUAL "none" AND NOT selected EQUAL 0))
        message(FATAL_ERROR "${name} reported incorrect selection coverage.")
    endif()
    string(JSON candidate ERROR_VARIABLE candidate_error GET "${response}" candidate_sha256)
    if(status STREQUAL "preview_ready" AND coverage STREQUAL "complete")
        string(LENGTH "${candidate}" candidate_size)
        if(NOT candidate_error STREQUAL "NOTFOUND" OR NOT candidate_size EQUAL 64 OR
           NOT candidate MATCHES "^[0-9a-f]+$")
            message(FATAL_ERROR "${name} omitted the complete candidate identity.")
        endif()
    elseif(candidate_error STREQUAL "NOTFOUND")
        message(FATAL_ERROR "${name} returned a candidate identity on an ineligible preview.")
    endif()
    string(ASCII 27 escape)
    foreach(secret IN ITEMS "REDACTED_" "${FIXTURE}" "${escape}" "réglages" "🎮")
        string(FIND "${response}" "${secret}" occurrence)
        if(NOT occurrence EQUAL -1)
            message(FATAL_ERROR "${name} exposed protected content.")
        endif()
    endforeach()
    set(report "${response}" PARENT_SCOPE)
    message(STATUS "${name} passed")
endfunction()

function(invoke_apply name expected_code expected_status)
    execute_process(
        COMMAND "${SETUP_EXECUTABLE}" migration-apply ${ARGN}
        WORKING_DIRECTORY "${CWD}"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE response
        ERROR_VARIABLE errors
        ENCODING UTF-8
        TIMEOUT 20
    )
    if(NOT "${code}" STREQUAL "${expected_code}" OR NOT "${errors}" STREQUAL "")
        message(FATAL_ERROR "${name} returned an unexpected exit status or stderr.")
    endif()
    string(JSON operation GET "${response}" operation)
    string(JSON status GET "${response}" status)
    if(NOT operation STREQUAL "migration-apply" OR NOT status STREQUAL expected_status)
        message(FATAL_ERROR "${name} returned an unexpected publication envelope.")
    endif()
    foreach(secret IN ITEMS "REDACTED_" "${FIXTURE}" "réglages" "🎮")
        string(FIND "${response}" "${secret}" occurrence)
        if(NOT occurrence EQUAL -1)
            message(FATAL_ERROR "${name} exposed protected content.")
        endif()
    endforeach()
    message(STATUS "${name} passed")
endfunction()

# Check that a diagnostic has the expected code and label policy. A fourth argument requires a blocker.
function(require_diagnostic expected_document expected_code expected_field)
    string(JSON count LENGTH "${report}" diagnostics)
    if(count EQUAL 0)
        message(FATAL_ERROR "Expected a ${expected_code} diagnostic.")
    endif()
    math(EXPR last "${count} - 1")
    foreach(index RANGE 0 ${last} 1)
        string(JSON document GET "${report}" diagnostics ${index} document)
        string(JSON code GET "${report}" diagnostics ${index} code)
        if(document STREQUAL expected_document AND code STREQUAL expected_code)
            string(JSON field ERROR_VARIABLE field_error GET "${report}" diagnostics ${index} field)
            if((expected_field STREQUAL "" AND NOT field_error STREQUAL "NOTFOUND") OR
               (field_error STREQUAL "NOTFOUND" AND field STREQUAL expected_field))
                if(ARGC GREATER 3)
                    string(JSON blocking ERROR_VARIABLE blocker_error GET "${report}" diagnostics ${index} blocking)
                    if(NOT blocker_error STREQUAL "NOTFOUND" OR NOT blocking)
                        continue()
                    endif()
                endif()
                return()
            endif()
        endif()
    endforeach()
    message(FATAL_ERROR "Expected a ${expected_code} diagnostic with the required label policy.")
endfunction()

invoke(apollo-complete 0 preview_ready complete migration-preview
    --format apollo --settings "${SETTINGS}" --apps "${APPS}")
require_diagnostic(settings security_setting pkey)
require_diagnostic(settings installation_setting file_apps)
require_diagnostic(settings unsupported_field "")
require_diagnostic(applications unsupported_field allow-client-commands)
require_diagnostic(applications unsupported_field "")
require_diagnostic(applications external_asset image-path)
require_diagnostic(applications predecessor_environment cmd)

string(JSON approved_digest GET "${report}" candidate_sha256)
invoke(repeated-apollo-complete 0 preview_ready complete migration-preview
    --apps "${APPS}" --settings "${SETTINGS}" --format apollo)
string(JSON repeated_digest GET "${report}" candidate_sha256)
if(NOT repeated_digest STREQUAL approved_digest)
    message(FATAL_ERROR "The same candidate changed identity.")
endif()
invoke(changed-apollo-settings 0 preview_ready complete migration-preview
    --format apollo --settings "${CHANGED_SETTINGS}" --apps "${APPS}")
string(JSON settings_digest GET "${report}" candidate_sha256)
invoke(changed-apollo-apps 0 preview_ready complete migration-preview
    --format apollo --settings "${SETTINGS}" --apps "${CHANGED_APPS}")
string(JSON apps_digest GET "${report}" candidate_sha256)
if(settings_digest STREQUAL approved_digest OR apps_digest STREQUAL approved_digest OR
   settings_digest STREQUAL apps_digest)
    message(FATAL_ERROR "Changed candidate content reused a previous identity.")
endif()

set(IMPORT_DESTINATION "${FIXTURE}/approved configuration")
set(IMPORT_BLOCKED "${FIXTURE}/unchanged destination")
invoke_apply(apply-changed-candidate 4 candidate_changed
    --format apollo --settings "${CHANGED_SETTINGS}" --apps "${APPS}"
    --destination "${IMPORT_BLOCKED}" --candidate "${approved_digest}")
if(EXISTS "${IMPORT_BLOCKED}")
    message(FATAL_ERROR "The changed candidate created a destination.")
endif()
invoke_apply(apply-invalid-candidate 2 invalid_arguments
    --format apollo --settings "${SETTINGS}" --apps "${APPS}"
    --destination "${IMPORT_BLOCKED}" --candidate "REDACTED_INVALID_DIGEST")
invoke_apply(apply-approved-candidate 0 applied
    --format apollo --settings "${SETTINGS}" --apps "${APPS}"
    --destination "${IMPORT_DESTINATION}" --candidate "${approved_digest}")
file(READ "${IMPORT_DESTINATION}/sunshine.conf" imported_settings)
file(READ "${IMPORT_DESTINATION}/apps.json" imported_apps)
string(JSON imported_app_first GET "${imported_apps}" apps 0 name)
if(NOT imported_settings MATCHES "keyboard[ \t]*=[ \t]*false" OR
   NOT imported_app_first STREQUAL "REDACTED_APP_NAME")
    message(FATAL_ERROR "The approved settings and applications were not published together.")
endif()
file(SHA256 "${IMPORT_DESTINATION}/sunshine.conf" published_settings)
file(SHA256 "${IMPORT_DESTINATION}/apps.json" published_apps)
invoke_apply(apply-refuses-existing 5 destination_exists
    --format apollo --settings "${SETTINGS}" --apps "${APPS}"
    --destination "${IMPORT_DESTINATION}" --candidate "${approved_digest}")
file(SHA256 "${IMPORT_DESTINATION}/sunshine.conf" observed_settings)
file(SHA256 "${IMPORT_DESTINATION}/apps.json" observed_apps)
file(GLOB import_staging "${FIXTURE}/.miranda-import-*")
if(NOT published_settings STREQUAL observed_settings OR NOT published_apps STREQUAL observed_apps OR import_staging)
    message(FATAL_ERROR "A completed or refused publication changed the destination unexpectedly.")
endif()

cmake_path(NATIVE_PATH SETTINGS native_settings)
invoke(sunshine-settings-only 0 preview_ready partial migration-preview
    --settings "${native_settings}" --format sunshine)
string(JSON selected_document GET "${report}" selected 0)
if(NOT selected_document STREQUAL "settings")
    message(FATAL_ERROR "The partial settings preview selected an unexpected document.")
endif()
invoke(sunshine-apps-only 0 preview_ready partial migration-preview --format sunshine --apps "${SUNSHINE_APPS}")
string(JSON selected_document GET "${report}" selected 0)
string(JSON count LENGTH "${report}" diagnostics)
if(NOT selected_document STREQUAL "applications" OR NOT count EQUAL 0)
    message(FATAL_ERROR "The supported Sunshine catalog produced an unexpected report.")
endif()

invoke(bad-format 2 invalid_arguments none migration-preview --format REDACTED_BAD_FORMAT --settings "${SETTINGS}")
invoke(unknown-option 2 invalid_arguments none migration-preview --format apollo --REDACTED_UNKNOWN "${SETTINGS}")
invoke(duplicate-option 2 invalid_arguments none migration-preview
    --format apollo --settings "${SETTINGS}" --settings "${SETTINGS}")
invoke(no-source 2 invalid_arguments none migration-preview --format apollo)
invoke(missing-value 2 invalid_arguments none migration-preview --format apollo --settings)
invoke(relative-source 2 invalid_arguments none migration-preview --format apollo --settings REDACTED_RELATIVE.conf)
invoke(nonfile-path-syntax 2 invalid_arguments none migration-preview
    --format apollo --settings "${SETTINGS}:REDACTED_STREAM")
invoke(unknown-operation 2 invalid_arguments none REDACTED_OPERATION --format apollo --settings "${SETTINGS}")

invoke(malformed-applications 3 source_rejected complete migration-preview
    --format sunshine --settings "${SETTINGS}" --apps "${MALFORMED}")
require_diagnostic(applications malformed_document catalog)
invoke(unavailable-source 3 source_rejected partial migration-preview
    --format sunshine --apps "${FIXTURE}/missing.json")
require_diagnostic(applications read_failed "")
invoke(directory-source 3 source_rejected partial migration-preview --format sunshine --settings "${CWD}")
require_diagnostic(settings read_failed "")
invoke(oversized-source 3 source_rejected partial migration-preview --format sunshine --settings "${OVERSIZED}")
require_diagnostic(settings size_limit "")

invoke(blocking-settings-after-app-warnings 3 source_rejected complete migration-preview
    --format sunshine --settings "${MALFORMED_SETTINGS}" --apps "${NOISY_APPS}")
require_diagnostic(settings malformed_document "" BLOCKING)

invoke(two-blockers-after-app-warnings 3 source_rejected complete migration-preview
    --format sunshine --settings "${MALFORMED_SETTINGS}" --apps "${REJECTED_NOISY_APPS}")
require_diagnostic(applications invalid_value name BLOCKING)
require_diagnostic(settings malformed_document "" BLOCKING)
string(JSON count LENGTH "${report}" diagnostics)
string(JSON truncated GET "${report}" diagnostics_truncated)
if(NOT count EQUAL 100 OR NOT truncated)
    message(FATAL_ERROR "The report lost its diagnostic bound while retaining both blockers.")
endif()

invoke(read-and-parse-blockers 3 source_rejected complete migration-preview
    --format sunshine --settings "${FIXTURE}/missing.conf" --apps "${MALFORMED}")
require_diagnostic(settings read_failed "" BLOCKING)
require_diagnostic(applications malformed_document catalog BLOCKING)

invoke(bounded-diagnostics 0 preview_ready partial migration-preview --format sunshine --settings "${NOISY}")
string(JSON count LENGTH "${report}" diagnostics)
string(JSON truncated GET "${report}" diagnostics_truncated)
if(NOT count EQUAL 100 OR NOT truncated)
    message(FATAL_ERROR "The diagnostic count or truncation property was incorrect.")
endif()

if(DEFINED PREVIEW_TEST_PYTHON)
    execute_process(
        COMMAND "${PREVIEW_TEST_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/test_miranda_setup_stdout.py"
            "${SETUP_EXECUTABLE}" "${SETTINGS}"
        WORKING_DIRECTORY "${CWD}"
        RESULT_VARIABLE output_test_result
        TIMEOUT 20
    )
    if(NOT "${output_test_result}" STREQUAL "0")
        message(FATAL_ERROR "The migration preview output failure test failed.")
    endif()
endif()

file(SHA256 "${SETTINGS}" settings_after)
file(SHA256 "${APPS}" apps_after)
file(GLOB cwd_contents "${CWD}/*")
if(NOT settings_before STREQUAL settings_after OR NOT apps_before STREQUAL apps_after OR cwd_contents)
    message(FATAL_ERROR "The preview modified source files or wrote to its working directory.")
endif()

# Remove only the uniquely named fixture directory created by this run.
get_filename_component(fixture_parent "${TEST_DIRECTORY}" REALPATH)
get_filename_component(fixture_path "${FIXTURE}" REALPATH)
cmake_path(IS_PREFIX fixture_parent "${fixture_path}" NORMALIZE in_test_directory)
if(NOT in_test_directory OR fixture_path STREQUAL fixture_parent)
    message(FATAL_ERROR "The fixture path moved outside its test directory.")
endif()
file(REMOVE_RECURSE "${fixture_path}")
message(STATUS "Windows migration-preview process checks passed. Source hashes are unchanged.")
