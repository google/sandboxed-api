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

# sandboxed_api/sandbox2/testcases:abort
add_executable(sandbox2_testcase_abort
  abort.cc
)
set_target_properties(sandbox2_testcase_abort PROPERTIES
  OUTPUT_NAME abort)
add_executable(sandbox2::testcase_abort ALIAS sandbox2_testcase_abort)
target_link_libraries(sandbox2_testcase_abort PRIVATE
  -static-pie
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2/testcases:add_policy_on_syscalls
add_executable(sandbox2_testcase_add_policy_on_syscalls
  add_policy_on_syscalls.cc
)
add_executable(sandbox2::testcase_add_policy_on_syscalls
  ALIAS sandbox2_testcase_add_policy_on_syscalls)
set_target_properties(sandbox2_testcase_add_policy_on_syscalls PROPERTIES
  OUTPUT_NAME add_policy_on_syscalls
)
target_link_libraries(sandbox2_testcase_add_policy_on_syscalls PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:buffer
add_executable(sandbox2_testcase_buffer
  buffer.cc
)
add_executable(sandbox2::testcase_buffer ALIAS sandbox2_testcase_buffer)
set_target_properties(sandbox2_testcase_buffer PROPERTIES
  OUTPUT_NAME buffer
)
target_link_libraries(sandbox2_testcase_buffer PRIVATE
  -static-pie
  sandbox2::buffer
  sapi::base
)

# sandboxed_api/sandbox2/testcases:ipc
add_executable(sandbox2_testcase_ipc
  ipc.cc
)
set_target_properties(sandbox2_testcase_ipc PROPERTIES
  OUTPUT_NAME ipc
)
add_executable(sandbox2::testcase_ipc ALIAS sandbox2_testcase_ipc)
target_link_libraries(sandbox2_testcase_ipc PRIVATE
  -static-pie
  absl::strings
  sandbox2::client
  sandbox2::comms
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2/testcases:malloc_system
add_executable(sandbox2_testcase_malloc_system
  malloc.cc
)
add_executable(sandbox2::testcase_malloc_system ALIAS
  sandbox2_testcase_malloc_system)
set_target_properties(sandbox2_testcase_malloc_system PROPERTIES
  OUTPUT_NAME malloc_system
)
target_link_libraries(sandbox2_testcase_malloc_system PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:minimal_dynamic
add_executable(sandbox2_testcase_minimal_dynamic
  minimal.cc
)
set_target_properties(sandbox2_testcase_minimal_dynamic PROPERTIES
  OUTPUT_NAME minimal_dynamic
)
add_executable(sandbox2::testcase_minimal_dynamic ALIAS
  sandbox2_testcase_minimal_dynamic)
target_link_libraries(sandbox2_testcase_minimal_dynamic PRIVATE
  sapi::base
)

# sandboxed_api/sandbox2/testcases:minimal
add_executable(sandbox2_testcase_minimal
  minimal.cc
)
add_executable(sandbox2::testcase_minimal ALIAS sandbox2_testcase_minimal)
set_target_properties(sandbox2_testcase_minimal PROPERTIES
  OUTPUT_NAME minimal
)
target_link_libraries(sandbox2_testcase_minimal PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:personality
add_executable(sandbox2_testcase_personality
  personality.cc
)
add_executable(sandbox2::testcase_personality ALIAS
  sandbox2_testcase_personality)
set_target_properties(sandbox2_testcase_personality PROPERTIES
  OUTPUT_NAME personality
)
target_link_libraries(sandbox2_testcase_personality PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:pidcomms
add_executable(sandbox2_testcase_pidcomms
  pidcomms.cc
)
add_executable(sandbox2::testcase_pidcomms ALIAS sandbox2_testcase_pidcomms)
set_target_properties(sandbox2_testcase_pidcomms PROPERTIES
  OUTPUT_NAME pidcomms
)
target_link_libraries(sandbox2_testcase_pidcomms PRIVATE
  -static-pie
  sandbox2::client
  sandbox2::comms
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2/testcases:policy
add_executable(sandbox2_testcase_policy
  policy.cc
)
add_executable(sandbox2::testcase_policy ALIAS sandbox2_testcase_policy)
set_target_properties(sandbox2_testcase_policy PROPERTIES
  OUTPUT_NAME policy
)
target_link_libraries(sandbox2_testcase_policy PRIVATE
  -static-pie
  Threads::Threads
  absl::core_headers
  sapi::base
)

# sandboxed_api/sandbox2/testcases:sandbox_detection
add_executable(sandbox2_testcase_sandbox_detection
  sandbox_detection.cc
)
add_executable(sandbox2::testcase_policy ALIAS sandbox2_testcase_sandbox_detection)
set_target_properties(sandbox2_testcase_sandbox_detection PROPERTIES
  OUTPUT_NAME sandbox_detection
)
target_link_libraries(sandbox2_testcase_sandbox_detection PRIVATE
  -static-pie
  absl::statusor
  sandbox2::client
  sandbox2::comms
  sandbox2::util
  sapi::base
)

# sandboxed_api/sandbox2/testcases:sanitizer
add_executable(sandbox2_testcase_sanitizer
  sanitizer.cc
)
add_executable(sandbox2::testcase_sanitizer ALIAS sandbox2_testcase_sanitizer)
set_target_properties(sandbox2_testcase_sanitizer PROPERTIES
  OUTPUT_NAME sanitizer
)
target_link_libraries(sandbox2_testcase_sanitizer PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:close_fds
add_executable(sandbox2_testcase_close_fds
  close_fds.cc
)
add_executable(sandbox2::testcase_close_fds ALIAS sandbox2_testcase_close_fds)
set_target_properties(sandbox2_testcase_close_fds PROPERTIES
  OUTPUT_NAME close_fds
)
target_link_libraries(sandbox2_testcase_close_fds PRIVATE
  sapi::base
  absl::check
  absl::log
  absl::strings
  absl::flat_hash_set
  sandbox2::sanitizer
)


# sandboxed_api/sandbox2/testcases:sleep
add_executable(sandbox2_testcase_sleep
  sleep.cc
)
add_executable(sandbox2::testcase_sleep ALIAS sandbox2_testcase_sleep)
set_target_properties(sandbox2_testcase_sleep PROPERTIES
  OUTPUT_NAME sleep
)
target_link_libraries(sandbox2_testcase_sleep PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:symbolize
add_executable(sandbox2_testcase_symbolize
  symbolize.cc
)
add_executable(sandbox2::testcase_symbolize ALIAS sandbox2_testcase_symbolize)
set_target_properties(sandbox2_testcase_symbolize PROPERTIES
  OUTPUT_NAME symbolize
)
target_link_libraries(sandbox2_testcase_symbolize PRIVATE
  -static-pie
  absl::core_headers
  absl::strings
  sapi::base
  sapi::raw_logging
  sapi::thread
  sandbox2::testcase_symbolize_lib
)

# sandboxed_api/sandbox2/testcases:symbolize_lib
add_library(sandbox2_testcase_symbolize_lib
  symbolize_lib.cc
  symbolize_lib.h
)
add_library(sandbox2::testcase_symbolize_lib ALIAS sandbox2_testcase_symbolize_lib)
target_link_libraries(sandbox2_testcase_symbolize_lib PRIVATE
  -static-pie
  absl::core_headers
  sapi::base
)
target_compile_options(sandbox2_testcase_symbolize_lib PRIVATE
  -fno-omit-frame-pointer
  -fno-unwind-tables
  -fno-asynchronous-unwind-tables
)

# sandboxed_api/sandbox2/testcases:starve
add_executable(sandbox2_testcase_starve
  starve.cc
)
add_executable(sandbox2::testcase_starve ALIAS sandbox2_testcase_starve)
set_target_properties(sandbox2_testcase_starve PROPERTIES
  OUTPUT_NAME starve
)
target_link_libraries(sandbox2_testcase_starve PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:tsync
add_executable(sandbox2_testcase_tsync
  tsync.cc
)
add_executable(sandbox2::testcase_tsync ALIAS sandbox2_testcase_tsync)
set_target_properties(sandbox2_testcase_tsync PROPERTIES
  OUTPUT_NAME tsync
)
target_link_libraries(sandbox2_testcase_tsync PRIVATE
  -static-pie
  sandbox2::client
  sandbox2::comms
  sapi::base
)

# sandboxed_api/sandbox2/testcases:malformed_version
add_executable(sandbox2_testcase_malformed_version
  malformed_version.cc
)
add_executable(sandbox2::testcase_malformed_version
  ALIAS sandbox2_testcase_malformed_version)
set_target_properties(sandbox2_testcase_malformed_version PROPERTIES
  OUTPUT_NAME malformed_version
)
target_link_libraries(sandbox2_testcase_malformed_version PRIVATE
  -static-pie
  absl::strings
  sandbox2::comms
  sapi::base
)

# sandboxed_api/sandbox2/testcases:main_thread_exit
add_executable(sandbox2_testcase_main_thread_exit
  main_thread_exit.cc
)
add_executable(sandbox2::testcase_main_thread_exit
  ALIAS sandbox2_testcase_main_thread_exit)
set_target_properties(sandbox2_testcase_main_thread_exit PROPERTIES
  OUTPUT_NAME main_thread_exit
)
target_link_libraries(sandbox2_testcase_main_thread_exit PRIVATE
  -static-pie
  absl::strings
  sandbox2::client
  sandbox2::comms
  sandbox2::network_proxy_client
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2/testcases:tsync_spawning_threads
add_executable(sandbox2_testcase_tsync_spawning_threads
  tsync_spawning_threads.cc
)
add_executable(sandbox2::testcase_tsync_spawning_threads
  ALIAS sandbox2_testcase_tsync_spawning_threads)
set_target_properties(sandbox2_testcase_tsync_spawning_threads PROPERTIES
  OUTPUT_NAME tsync_spawning_threads
)
target_link_libraries(sandbox2_testcase_tsync_spawning_threads PRIVATE
  -static-pie
  sandbox2::client
  sandbox2::comms
  sapi::base
)

# sandboxed_api/sandbox2/testcases:limits
add_executable(sandbox2_testcase_limits
  limits.cc
)
add_executable(sandbox2::testcase_limits ALIAS sandbox2_testcase_limits)
set_target_properties(sandbox2_testcase_limits PROPERTIES
  OUTPUT_NAME limits
)
target_link_libraries(sandbox2_testcase_limits PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:mmap
add_executable(sandbox2_testcase_mmap
  mmap.cc
)
add_executable(sandbox2::testcase_mmap ALIAS sandbox2_testcase_mmap)
set_target_properties(sandbox2_testcase_mmap PROPERTIES
  OUTPUT_NAME mmap
)
target_link_libraries(sandbox2_testcase_mmap PRIVATE
  -static-pie
  sapi::base
)

# sandboxed_api/sandbox2/testcases:namespace
add_executable(sandbox2_testcase_namespace
  namespace.cc
)
add_executable(sandbox2::testcase_namespace ALIAS sandbox2_testcase_namespace)
set_target_properties(sandbox2_testcase_namespace PROPERTIES
  OUTPUT_NAME namespace
)
target_link_libraries(sandbox2_testcase_namespace PRIVATE
  -static-pie
  absl::check
  absl::flat_hash_set
  absl::strings
  sandbox2::comms
  sapi::base
  sapi::file_base
  sapi::fileops
)

# sandboxed_api/sandbox2/testcases:network_proxy
add_executable(sandbox2_testcase_network_proxy
  network_proxy.cc
)
add_executable(sandbox2::testcase_network_proxy ALIAS sandbox2_testcase_network_proxy)
set_target_properties(sandbox2_testcase_network_proxy PROPERTIES
  OUTPUT_NAME network_proxy
)
target_link_libraries(sandbox2_testcase_network_proxy PRIVATE
  absl::check
  absl::flags
  absl::flags_parse
  absl::log
  absl::log_globals
  absl::log_initialize
  absl::log_severity
  absl::status
  absl::status_macros
  absl::statusor
  absl::strings
  absl::str_format
  sandbox2::client
  sandbox2::comms
  sandbox2::network_proxy_client
  sapi::base
  sapi::file_base
  sapi::fileops
)

# sandboxed_api/sandbox2/testcases:custom_fork
add_executable(sandbox2_testcase_custom_fork
  custom_fork.cc
)
add_executable(sandbox2::testcase_custom_fork ALIAS sandbox2_testcase_custom_fork)
set_target_properties(sandbox2_testcase_custom_fork PROPERTIES
  OUTPUT_NAME custom_fork
)
target_link_libraries(sandbox2_testcase_custom_fork PRIVATE
  sandbox2::comms
  sandbox2::forkingclient
  sapi::base
)

# sandboxed_api/sandbox2/testcases:util_communicate
add_executable(sandbox2_testcase_util_communicate
  util_communicate.cc
)
add_executable(sandbox2::testcase_util_communicate ALIAS sandbox2_testcase_util_communicate)
set_target_properties(sandbox2_testcase_util_communicate PROPERTIES
  OUTPUT_NAME util_communicate
)
target_link_libraries(sandbox2_testcase_util_communicate PRIVATE
  sapi::base
)

# sandboxed_api/sandbox2/testcases:posix_timers
add_executable(sandbox2_testcase_posix_timers
  posix_timers.cc
)
add_executable(sandbox2::testcase_posix_timers ALIAS sandbox2_testcase_posix_timers)
set_target_properties(sandbox2_testcase_posix_timers PROPERTIES
  OUTPUT_NAME posix_timers
)
target_link_libraries(sandbox2_testcase_posix_timers PRIVATE
  -static-pie
  -lrt
  absl::check
  absl::flags
  absl::flags_parse
  absl::log
  absl::log_globals
  absl::log_initialize
  absl::log_severity
  absl::strings
  absl::time
  sapi::base
)

# sandboxed_api/sandbox2/testcases:execveat
add_executable(sandbox2_testcase_execveat
  execveat.cc
)
add_executable(sandbox2::testcase_execveat ALIAS sandbox2_testcase_execveat)
set_target_properties(sandbox2_testcase_execveat PROPERTIES
  OUTPUT_NAME execveat
)
target_link_libraries(sandbox2_testcase_execveat PRIVATE
  -static-pie
  sapi::base
  sandbox2::client
  sandbox2::comms
  sandbox2::policy
  sandbox2::util
)

# sandboxed_api/sandbox2/testcases:terminate_process_group
add_executable(sandbox2_testcase_terminate_process_group
  terminate_process_group.cc
)
add_executable(sandbox2::testcase_execveat ALIAS sandbox2_testcase_terminate_process_group)
set_target_properties(sandbox2_testcase_terminate_process_group PROPERTIES
  OUTPUT_NAME terminate_process_group
)
add_dependencies(sandbox2_testcase_terminate_process_group
  sandbox2::testcase_terminate_process_group_sandboxee
)
target_link_libraries(sandbox2_testcase_terminate_process_group PRIVATE
  sapi::base
  absl::check
  absl::flags
  absl::flags_parse
  absl::log_globals
  absl::log_initialize
  absl::log_severity
  sandbox2::comms
  sandbox2::executor
  sandbox2::global_forkserver
  sandbox2::policybuilder
  sandbox2::result
  sandbox2::sandbox2
  sapi::testing
)

# sandboxed_api/sandbox2/testcases:terminate_process_group_sandboxee
add_executable(sandbox2_testcase_terminate_process_group_sandboxee
  terminate_process_group_sandboxee.cc
)
add_executable(sandbox2::testcase_terminate_process_group_sandboxee ALIAS sandbox2_testcase_terminate_process_group_sandboxee)
set_target_properties(sandbox2_testcase_terminate_process_group_sandboxee PROPERTIES
  OUTPUT_NAME terminate_process_group_sandboxee
)
target_link_libraries(sandbox2_testcase_terminate_process_group_sandboxee PRIVATE
  -static-pie
  sapi::base
  absl::check
  sandbox2::comms
)

# sandboxed_api/sandbox2/testcases:shared_memory
add_executable(sandbox2_testcase_shared_memory
  shared_memory.cc
)
set_target_properties(sandbox2_testcase_shared_memory PROPERTIES
  OUTPUT_NAME shared_memory)
add_executable(sandbox2::testcase_shared_memory ALIAS sandbox2_testcase_shared_memory)
target_link_libraries(sandbox2_testcase_shared_memory PRIVATE
  -static-pie
  sandbox2::comms
  sandbox2::client
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2/testcases:pthreads
add_executable(sandbox2_testcase_pthreads
  pthreads.cc
)
add_executable(sandbox2::testcase_pthreads ALIAS sandbox2_testcase_pthreads)
set_target_properties(sandbox2_testcase_pthreads PROPERTIES
  OUTPUT_NAME pthreads
)
target_link_libraries(sandbox2_testcase_pthreads PRIVATE
  sandbox2::comms
  sandbox2::forkingclient
  sapi::base
)

# sandboxed_api/sandbox2/testcases:sendrecv
add_executable(sandbox2_testcase_sendrecv
  sendrecv.cc
)
add_executable(sandbox2::testcase_sendrecv ALIAS sandbox2_testcase_sendrecv)
set_target_properties(sandbox2_testcase_sendrecv PROPERTIES
  OUTPUT_NAME sendrecv
)
target_link_libraries(sandbox2_testcase_sendrecv PRIVATE
  -static-pie
  absl::check
  absl::log
  sandbox2::comms
  sapi::base
)

# sandboxed_api/sandbox2/testcases:vfork
add_executable(sandbox2_testcase_vfork
  vfork.cc
)
add_executable(sandbox2::testcase_vfork ALIAS sandbox2_testcase_vfork)
set_target_properties(sandbox2_testcase_vfork PROPERTIES
  OUTPUT_NAME vfork
)
target_link_libraries(sandbox2_testcase_vfork PRIVATE
  -static-pie
  sapi::base
  sapi::config
)
