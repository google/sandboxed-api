# Copyright 2019 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

add_subdirectory(tools/filewrapper)
add_subdirectory(sandbox2)
add_subdirectory(tests)
add_subdirectory(util)
if(NOT SAPI_CLANG_TOOL_EXECUTABLE)
  add_subdirectory(tools/clang_generator)
endif()
add_subdirectory(lwbox/runtime)
add_subdirectory(examples)

# sandboxed_api:embed_toc
add_library(sapi_embed_toc INTERFACE
  embed_toc.h
)
add_library(sapi::embed_toc ALIAS sapi_embed_toc)
target_include_directories(sapi_embed_toc INTERFACE
  "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(sapi_embed_toc INTERFACE
  absl::strings
)

# sandboxed_api:config
add_library(sapi_config ${SAPI_LIB_TYPE}
  config.cc
  config.h
)
add_library(sapi::config ALIAS sapi_config)
target_link_libraries(sapi_config
  PRIVATE sapi::base
  PUBLIC absl::config
)

# sandboxed_api:sandbox_config
add_library(sapi_sandbox_config ${SAPI_LIB_TYPE}
  sandbox_config.cc
  sandbox_config.h
)
add_library(sapi::sandbox_config ALIAS sapi_sandbox_config)
target_link_libraries(sapi_sandbox_config
  PRIVATE absl::base
          absl::core_headers
          absl::linked_hash_map
          absl::log
          absl::log_globals
          absl::synchronization
          absl::time
          sapi::base
          sapi::embed_toc
          sapi::fileops
          sandbox2::executor
          sandbox2::fork_client
          sandbox2::limits
          sandbox2::policy
          sandbox2::policybuilder
          sandbox2::sandbox_config
  PUBLIC absl::check
)

# sandboxed_api:embed_file
add_library(sapi_embed_file ${SAPI_LIB_TYPE}
  embed_file.cc
  embed_file.h
)
add_library(sapi::embed_file ALIAS sapi_embed_file)
target_link_libraries(sapi_embed_file
  PRIVATE absl::status
          absl::status_macros
          absl::statusor
          absl::strings
          sandbox2::minielf
          sandbox2::util
          sapi::base
          sapi::embed_toc
          sapi::raw_logging
  PUBLIC absl::flat_hash_map
         absl::synchronization
         sapi::fileops
)

# sandboxed_api:shared_memory_rpcchannel
add_library(sapi_shared_memory_rpcchannel ${SAPI_LIB_TYPE}
  shared_memory_rpcchannel.cc
  shared_memory_rpcchannel.h
)
add_library(sapi::shared_memory_rpcchannel ALIAS sapi_shared_memory_rpcchannel)
target_link_libraries(sapi_shared_memory_rpcchannel
  PRIVATE sapi::rpcchannel
          absl::btree
          absl::check
          absl::core_headers
          absl::log_globals
          absl::status
          absl::statusor
          absl::span
          absl::synchronization
          sapi::base
          sapi::status
)

# sandboxed_api:passthrough_backend
add_library(sapi_passthrough_backend ${SAPI_LIB_TYPE}
  passthrough_backend.h
  passthrough_rpcchannel.cc
  passthrough_rpcchannel.h
)
add_library(sapi::passthrough_backend ALIAS sapi_passthrough_backend)
target_link_libraries(sapi_passthrough_backend
  PRIVATE absl::any_invocable
          absl::flat_hash_set
          absl::status
          absl::statusor
          absl::span
          absl::synchronization
          absl::time
          sapi::base
          sapi::call
          sapi::rpcchannel
          sapi::sandbox_config
          sapi::var_type
          ${CMAKE_DL_LIBS}
  PUBLIC absl::check
)

# sandboxed_api:sandbox2_rpcchannel
add_library(sapi_sandbox2_rpcchannel ${SAPI_LIB_TYPE}
  sandbox2_rpcchannel.cc
  sandbox2_rpcchannel.h
)
add_library(sapi::sandbox2_rpcchannel ALIAS sapi_sandbox2_rpcchannel)
target_link_libraries(sapi_sandbox2_rpcchannel
  PRIVATE absl::log
          absl::status_macros
          absl::strings
          sapi::base
          sapi::config
          sapi::fileops
          sandbox2::comms
          sandbox2::util
  PUBLIC absl::any_invocable
         absl::core_headers
         absl::span
         absl::status
         absl::statusor
         absl::synchronization
         sapi::call
         sapi::recursive_mutex
         sapi::rpcchannel
         sapi::var_type
)

# sandboxed_api:sandbox2_backend
add_library(sapi_sandbox2_backend ${SAPI_LIB_TYPE}
  sandbox2_backend.cc
  sandbox2_backend.h
)
add_library(sapi::sandbox2_backend ALIAS sapi_sandbox2_backend)
target_link_libraries(sapi_sandbox2_backend
  PRIVATE absl::any_invocable
          absl::core_headers
          absl::flat_hash_map
          absl::flat_hash_set
          absl::hash
          absl::log
          absl::log_globals
          absl::no_destructor
          absl::status
          absl::status_macros
          absl::statusor
          absl::strings
          absl::synchronization
          absl::time
          sapi::base
          sapi::embed_file
          sapi::file_base
          sapi::embed_toc
          sapi::runfiles
          sapi::rpcchannel
          sapi::sandbox2_rpcchannel
          sapi::sandbox_config
          sapi::shared_memory_rpcchannel
          sandbox2::buffer
          sandbox2::comms
          sandbox2::executor
          sandbox2::fork_client
          sandbox2::notify
          sandbox2::policy
          sandbox2::policybuilder
          sandbox2::result
          sandbox2::sandbox2
  PUBLIC absl::check
)

# sandboxed_api:sapi
add_library(sapi_sapi ${SAPI_LIB_TYPE}
  sandbox.cc
  sandbox.h
  transaction.cc
  transaction.h
)
add_library(sapi::sapi ALIAS sapi_sapi)
target_link_libraries(sapi_sapi
  PRIVATE absl::base
          absl::any_invocable
          absl::cleanup
          absl::dynamic_annotations
          absl::flat_hash_map
          absl::flat_hash_set
          absl::log
          absl::log_globals
          absl::span
          absl::status
          absl::status_macros
          absl::statusor
          absl::str_format
          absl::strings
          absl::synchronization
          sapi::call
          sapi::shared_memory_rpcchannel
          sapi::strerror
          sandbox2::sandbox_config
          sandbox2::fork_client
          sandbox2::util
          sapi::embed_file
          sapi::embed_toc
          sapi::var_type
          sapi::vars
          sapi::rpcchannel
  PUBLIC absl::check
         absl::core_headers
         sandbox2::sandbox2
         sapi::base
         sapi::sandbox_config
         sapi::passthrough_backend
         sapi::sandbox2_backend
         sapi::status
)

# sandboxed_api:call
add_library(sapi_call ${SAPI_LIB_TYPE}
  call.h
)
add_library(sapi::call ALIAS sapi_call)
target_link_libraries(sapi_call PRIVATE
  absl::core_headers
  sapi::var_type
  sapi::base
)

# sandboxed_api:lenval_core
add_library(sapi_lenval_core ${SAPI_LIB_TYPE}
  lenval_core.h
)
add_library(sapi::lenval_core ALIAS sapi_lenval_core)
target_link_libraries(sapi_lenval_core PRIVATE
  sapi::base
)

# sandboxed_api:var_type
add_library(sapi_var_type ${SAPI_LIB_TYPE}
  var_type.h
)
add_library(sapi::var_type ALIAS sapi_var_type)
target_link_libraries(sapi_var_type PRIVATE
  sapi::base
)

# sandboxed_api:rpcchannel
add_library(sapi_rpcchannel ${SAPI_LIB_TYPE}
  rpcchannel.h
)
add_library(sapi::rpcchannel ALIAS sapi_rpcchannel)
target_link_libraries(sapi_rpcchannel
  PRIVATE sapi::base
  PUBLIC absl::any_invocable
         absl::span
         absl::status
         absl::statusor
         sapi::call
         sapi::var_type
)

# sandboxed_api:vars
add_library(sapi_vars ${SAPI_LIB_TYPE}
  var_abstract.cc
  var_abstract.h
  var_array.h
  var_callback.h
  var_int.cc
  var_int.h
  var_lenval.cc
  var_lenval.h
  var_proto.h
  var_ptr.h
  var_reg.h
  var_struct.h
  var_void.h
  vars.h
)
add_library(sapi::vars ALIAS sapi_vars)
target_link_libraries(sapi_vars
  PRIVATE absl::span
          absl::utility
          sandbox2::util
          sapi::base
          sapi::var_type
  PUBLIC absl::any_invocable
         absl::check
         absl::die_if_null
         absl::log
         absl::status
         absl::status_macros
         absl::statusor
         absl::strings
         absl::str_format
         sandbox2::comms
         sapi::call
         sapi::checked_math
         sapi::lenval_core
         sapi::proto_helper
         sapi::rpcchannel
         sapi::status
)

# sandboxed_api:function_call_helper
add_library(sapi_function_call_helper ${SAPI_LIB_TYPE}
  function_call_helper.h
)
add_library(sapi::function_call_helper ALIAS sapi_function_call_helper)
target_link_libraries(sapi_function_call_helper
  PUBLIC absl::log
          protobuf::libprotobuf
          sapi::call
          sapi::lenval_core
          sapi::proto_arg_proto
          sapi::proto_helper
          sapi::var_type
)

# sapi::client_message_handler
add_library(sapi_client_message_handler ${SAPI_LIB_TYPE}
  client_message_handler.cc
)
add_library(sapi::client_message_handler ALIAS sapi_client_message_handler)
target_link_libraries(sapi_client_message_handler PRIVATE
  absl::check
  absl::core_headers
  absl::log
  absl::log_flags
  absl::log_initialize
  absl::statusor
  absl::strings
  sapi::base
  sapi::call
  sapi::lenval_core
  sapi::function_call_helper
)

# sandboxed_api:client
add_library(sapi_client ${SAPI_LIB_TYPE}
  client.cc
  trampolines.S
)
add_library(sapi::client ALIAS sapi_client)
target_link_libraries(sapi_client
  PRIVATE absl::check
          absl::core_headers
          absl::dynamic_annotations
          absl::flags_parse
          absl::log
          absl::log_flags
          absl::log_initialize
          absl::span
          absl::statusor
          absl::strings
          sandbox2::comms
          sandbox2::forkingclient
          sandbox2::logsink
          sapi::base
          sapi::call
          sapi::lenval_core
          ${CMAKE_DL_LIBS}
)

if(BUILD_TESTING AND SAPI_BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
  # sandboxed_api:embed_file_test
  add_executable(embed_file_test
    embed_file_test.cc
  )
  target_link_libraries(embed_file_test PRIVATE
    absl::memory
    absl::status
    absl::status_matchers
    absl::strings
    sapi::embed_file
    sapi::test_main
  )

  # sandboxed_api:sandbox_config_test
  add_executable(sandbox_config_test
    sandbox_config_test.cc
  )
  target_link_libraries(sandbox_config_test PRIVATE
    absl::linked_hash_map
    sapi::sandbox_config
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox_config_test)

  # sandboxed_api:shared_memory_rpcchannel_test
  add_executable(shared_memory_rpcchannel_test
    shared_memory_rpcchannel_test.cc
  )
  target_link_libraries(shared_memory_rpcchannel_test
    PRIVATE absl::any_invocable
            absl::check
            absl::status
            absl::statusor
            absl::status_matchers
            absl::strings
            benchmark
            sapi::shared_memory_rpcchannel
            sapi::test_main
            sapi::testing
  )

  # sandboxed_api:testing
  add_library(sapi_testing ${SAPI_LIB_TYPE}
    testing.cc
    testing.h
  )
  add_library(sapi::testing ALIAS sapi_testing)
  target_link_libraries(sapi_testing
   PRIVATE absl::status_matchers
           absl::strings
           sapi::file_base
           sapi::base
   PUBLIC gmock
          gtest
          sapi::config
          sandbox2::allowlists_all_syscalls
          sandbox2::policybuilder
  )
endif()

# Install headers and libraries, excluding tools, tests and examples
foreach(_dir IN ITEMS . lwbox/runtime sandbox2 sandbox2/allowlists sandbox2/network_proxy sandbox2/unwind sandbox2/util util)
  get_property(_sapi_targets DIRECTORY ${_dir} PROPERTY BUILDSYSTEM_TARGETS)
  list(FILTER _sapi_targets INCLUDE REGEX ^\(sapi|sandbox2\).*)
  list(FILTER _sapi_targets EXCLUDE REGEX _test)
  install(TARGETS ${_sapi_targets}
          DESTINATION ${CMAKE_INSTALL_LIBDIR})
  set_property(TARGET ${_sapi_targets} PROPERTY SOVERSION 1)
endforeach()

file(GLOB_RECURSE _sapi_headers true ${CMAKE_CURRENT_LIST_DIR}/*.h)
list(FILTER _sapi_headers EXCLUDE REGEX /\(tools|examples\)/)
foreach(_file ${_sapi_headers})
  cmake_path(GET _file PARENT_PATH _dir)
  cmake_path(RELATIVE_PATH _dir BASE_DIRECTORY ${CMAKE_CURRENT_LIST_DIR})
  install(FILES ${_file}
          DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/sandboxed_api/${_dir})
endforeach()

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/sapi.pc.in"
  "${PROJECT_BINARY_DIR}/sapi.pc"
  @ONLY
)

install(FILES "${PROJECT_BINARY_DIR}/sapi.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
