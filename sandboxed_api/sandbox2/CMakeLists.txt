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

add_subdirectory(allowlists)
add_subdirectory(examples)
add_subdirectory(unwind)
add_subdirectory(util)
add_subdirectory(network_proxy)

# sandboxed_api/sandbox2:bpfdisassembler
add_library(sandbox2_bpfdisassembler ${SAPI_LIB_TYPE}
  bpfdisassembler.cc
  bpfdisassembler.h
)
add_library(sandbox2::bpfdisassembler ALIAS sandbox2_bpfdisassembler)
target_link_libraries(sandbox2_bpfdisassembler
  PUBLIC absl::span
  PRIVATE absl::strings
          sapi::base
)

# sandboxed_api/sandbox2:bpf_evaluator
add_library(sandbox2_bpf_evaluator ${SAPI_LIB_TYPE}
  bpf_evaluator.cc
  bpf_evaluator.h
)
add_library(sandbox2::bpf_evaluator ALIAS sandbox2_bpf_evaluator)
target_link_libraries(sandbox2_bpf_evaluator
  PUBLIC absl::span
         absl::statusor
  PRIVATE absl::status
          absl::status_macros
          absl::strings
          sapi::base
)

# sandboxed_api/sandbox2:regs
add_library(sandbox2_regs ${SAPI_LIB_TYPE}
  regs.cc
  regs.h
)
add_library(sandbox2::regs ALIAS sandbox2_regs)
target_link_libraries(sandbox2_regs
  PUBLIC absl::status
         absl::statusor
         sapi::config
         sandbox2::syscall
  PRIVATE absl::core_headers
          absl::status_macros
          absl::strings
          sapi::strerror
          sapi::base
          sapi::status
)

# sandboxed_api/sandbox2:syscall
add_library(sandbox2_syscall ${SAPI_LIB_TYPE}
  syscall.cc
  syscall.h
  syscall_defs.cc
  syscall_defs.h
)
add_library(sandbox2::syscall ALIAS sandbox2_syscall)
target_link_libraries(sandbox2_syscall
  PRIVATE absl::algorithm_container
          absl::span
          absl::statusor
          absl::status_macros
          absl::str_format
          absl::strings
          sandbox2::util
          sapi::base
  PUBLIC absl::log
)

# sandboxed_api/sandbox2:result
add_library(sandbox2_result ${SAPI_LIB_TYPE}
  result.cc
  result.h
)
add_library(sandbox2::result ALIAS sandbox2_result)
target_link_libraries(sandbox2_result PRIVATE
  absl::base
  absl::strings
  absl::str_format
  sapi::config
  sandbox2::regs
  sandbox2::syscall
  sandbox2::util
  sapi::base
  sapi::status
)

# sandboxed_api/sandbox2:logserver_proto
sapi_protobuf_generate_cpp(_sandbox2_logserver_pb_h _sandbox2_logserver_pb_cc
  logserver.proto
)
add_library(sandbox2_logserver_proto ${SAPI_LIB_TYPE}
  ${_sandbox2_logserver_pb_cc}
  ${_sandbox2_logserver_pb_h}
)
add_library(sandbox2::logserver_proto ALIAS sandbox2_logserver_proto)
target_link_libraries(sandbox2_logserver_proto
  PRIVATE sapi::base
  PUBLIC protobuf::libprotobuf
)

# sandboxed_api/sandbox2:logserver
add_library(sandbox2_logserver ${SAPI_LIB_TYPE}
  logserver.cc
  logserver.h
)
add_library(sandbox2::logserver ALIAS sandbox2_logserver)
target_link_libraries(sandbox2_logserver
  PRIVATE sandbox2::comms
          sandbox2::logserver_proto
          sapi::base
  PUBLIC absl::log
)

# sandboxed_api/sandbox2:logsink
add_library(sandbox2_logsink ${SAPI_LIB_TYPE}
  logsink.cc
  logsink.h
)
add_library(sandbox2::logsink ALIAS sandbox2_logsink)
target_link_libraries(sandbox2_logsink
  PRIVATE absl::strings
          sandbox2::comms
          sandbox2::logserver_proto
          sapi::base
  PUBLIC absl::synchronization
         absl::log
)

# sandboxed_api/sandbox2:ipc
add_library(sandbox2_ipc ${SAPI_LIB_TYPE}
  ipc.cc
  ipc.h
)
add_library(sandbox2::ipc ALIAS sandbox2_ipc)
target_link_libraries(sandbox2_ipc PRIVATE
  absl::core_headers
  absl::strings
  sandbox2::comms
  sandbox2::logserver
  sandbox2::logsink
  sandbox2::network_proxy_client
  sandbox2::network_proxy_server
  sapi::base
  sapi::thread
)

# sandboxed_api/sandbox2:policy
add_library(sandbox2_policy ${SAPI_LIB_TYPE}
  policy.cc
  policy.h
)
add_library(sandbox2::policy ALIAS sandbox2_policy)
target_link_libraries(sandbox2_policy
 PRIVATE absl::check
         absl::log
         absl::strings
         sandbox2::bpf_helper
         sandbox2::bpfdisassembler
         sandbox2::flags
         sandbox2::regs
         sandbox2::seccomp_unotify
         sandbox2::syscall
         sapi::base
         sapi::config
 PUBLIC sandbox2::network_proxy_filtering
        sandbox2::namespace
)

# sandboxed_api/sandbox2:notify
add_library(sandbox2_notify ${SAPI_LIB_TYPE}
  notify.h
)
add_library(sandbox2::notify ALIAS sandbox2_notify)
target_link_libraries(sandbox2_notify
  PUBLIC absl::core_headers
         absl::log
         absl::str_format
         sandbox2::comms
         sandbox2::result
         sandbox2::syscall
         sandbox2::util
  PRIVATE sapi::base
)

# sandboxed_api/sandbox2:limits
add_library(sandbox2_limits ${SAPI_LIB_TYPE}
  limits.h
)
add_library(sandbox2::limits ALIAS sandbox2_limits)
target_link_libraries(sandbox2_limits PRIVATE
  absl::core_headers
  absl::time
  sapi::base
)

# sandboxed_api/sandbox2:sandbox_config
add_library(sandbox2_sandbox_config ${SAPI_LIB_TYPE}
  sandbox_config.h
)
add_library(sandbox2::sandbox_config ALIAS sandbox2_sandbox_config)
target_link_libraries(sandbox2_sandbox_config PRIVATE
  absl::core_headers
  sapi::base
)

# sandboxed_api/sandbox2:forkserver_bin
add_executable(sandbox2_forkserver_bin
  forkserver_bin.cc
)
set_target_properties(sandbox2_forkserver_bin PROPERTIES
    OUTPUT_NAME forkserver_bin)
add_executable(sandbox2::forkserver_bin ALIAS sandbox2_forkserver_bin)
target_link_libraries(sandbox2_forkserver_bin PRIVATE
  absl::log_globals
  absl::log_severity
  absl::status
  sandbox2::client
  sandbox2::comms
  sandbox2::forkserver
  sandbox2::sanitizer
  sandbox2::unwind
  sandbox2::util
  sapi::base
  sapi::raw_logging
)

# sandboxed_api/sandbox2:forkserver_bin_embed
sapi_cc_embed_data(NAME sandbox2_forkserver_bin_embed
  OUTPUT_NAME forkserver_bin_embed
  NAMESPACE ""
  SOURCES sandbox2::forkserver_bin
)
add_library(sandbox2::forkserver_bin_embed ALIAS sandbox2_forkserver_bin_embed)

# sandboxed_api/sandbox2:global_forkserver
add_library(sandbox2_global_forkserver ${SAPI_LIB_TYPE}
  global_forkclient.cc
  global_forkclient.h
)
add_library(sandbox2::global_forkserver ALIAS sandbox2_global_forkserver)
target_link_libraries(sandbox2_global_forkserver
  PRIVATE absl::algorithm_container
          absl::cleanup
          absl::no_destructor
          absl::strings
          absl::status_macros
          absl::log
          sandbox2::flags
          sandbox2::forkserver_bin_embed
          sandbox2::util
          sapi::base
          sapi::config
          sapi::embed_file
          sapi::fileops
          sapi::raw_logging
  PUBLIC absl::core_headers
         absl::flags
         absl::flat_hash_map
         absl::status
         absl::statusor
         absl::synchronization
         protobuf::libprotobuf
         sandbox2::comms
         sandbox2::fork_client
         sandbox2::forkserver_proto
         sandbox2::mounts
         sandbox2::mount_tree_proto
)

# sandboxed_api/sandbox2:start_global_forkserver_lib_constructor
# Use only if Sandbox2 global forkserver has to be started very early on.
# By default the forkserver is started on demand.
add_library(sandbox2_start_global_forkserver_lib_constructor STATIC
  global_forkclient_lib_ctor.cc
)
add_library(sandbox2::start_global_forkserver_lib_constructor ALIAS
  sandbox2_start_global_forkserver_lib_constructor)
target_link_libraries(sandbox2_start_global_forkserver_lib_constructor PRIVATE
  absl::core_headers
  sapi::base
  sandbox2::comms
  sandbox2::fork_client
  sandbox2::global_forkserver
)

# sandboxed_api/sandbox2:executor
add_library(sandbox2_executor ${SAPI_LIB_TYPE}
  executor.cc
  executor.h
)
add_library(sandbox2::executor ALIAS sandbox2_executor)
target_link_libraries(sandbox2_executor
  PRIVATE absl::cleanup
          absl::status
          sandbox2::forkserver_proto
          sandbox2::ipc
          sandbox2::limits
          sandbox2::namespace
          sandbox2::util
          sapi::base
          sapi::status_proto
  PUBLIC absl::log
         absl::span
         absl::statusor
         absl::strings
         sapi::fileops
         sapi::status
         sandbox2::fork_client
         sandbox2::global_forkserver
)

# sandboxed_api/sandbox2:sandbox2
add_library(sandbox2_sandbox2 ${SAPI_LIB_TYPE}
  sandbox2.cc
  sandbox2.h
)
add_library(sandbox2::sandbox2 ALIAS sandbox2_sandbox2)
target_link_libraries(sandbox2_sandbox2
  PRIVATE absl::core_headers
          absl::check
          absl::flat_hash_set
          absl::log
          absl::memory
          absl::optional
          absl::str_format
          absl::strings
          sandbox2::forkserver_proto
          sandbox2::monitor_ptrace
          sandbox2::monitor_unotify
          sandbox2::config_proto
          sapi::base
  PUBLIC absl::die_if_null
         absl::flat_hash_map
         absl::source_location
         absl::status
         absl::status_macros
         absl::statusor
         absl::time
         sapi::config
         sapi::fileops
         sapi::temp_file
         sandbox2::buffer
         sandbox2::client
         sandbox2::comms
         sandbox2::allowlists_enable_landlock
         sandbox2::sandbox_config
         sandbox2::executor
         sandbox2::fork_client
         sandbox2::global_forkserver
         sandbox2::ipc
         sandbox2::limits
         sandbox2::logsink
         sandbox2::monitor_base
         sandbox2::mounts
         sandbox2::mount_tree_proto
         sandbox2::namespace
         sandbox2::network_proxy_client
         sandbox2::network_proxy_server
         sandbox2::notify
         sandbox2::policy
         sandbox2::policybuilder
         sandbox2::regs
         sandbox2::result
         sandbox2::syscall
         sandbox2::util
)


# sandboxed_api/sandbox2:stack_trace
add_library(sandbox2_stack_trace ${SAPI_LIB_TYPE}
  stack_trace.cc
  stack_trace.h
)
add_library(sandbox2::stack_trace ALIAS sandbox2_stack_trace)
target_link_libraries(sandbox2_stack_trace
  PRIVATE absl::cleanup
          absl::flags
          absl::log
          absl::memory
          absl::status
          absl::strings
          absl::time
          sandbox2::allowlists_enable_landlock
          sandbox2::allowlists_unrestricted_networking
          sandbox2::bpf_helper
          sandbox2::client
          sandbox2::flags
          sandbox2::limits
          sandbox2::mounts
          sandbox2::policybuilder
          sandbox2::util
          sandbox2::unwind_proto
          sapi::base
          sapi::file_base
          sapi::fileops
          sapi::file_helpers
          sapi::status
          sapi::temp_file
  PUBLIC absl::check
         absl::statusor
         sandbox2::comms
         sandbox2::executor
         sandbox2::namespace
         sandbox2::policy
         sandbox2::result
         sandbox2::regs
)


# sandboxed_api/sandbox2:monitor_base
add_library(sandbox2_monitor_base ${SAPI_LIB_TYPE}
  monitor_base.cc
  monitor_base.h
)
add_library(sandbox2::monitor_base ALIAS sandbox2_monitor_base)
target_link_libraries(sandbox2_monitor_base
  PRIVATE absl::bind_front
          absl::check
          absl::cleanup
          absl::flags
          absl::log
          absl::strings
          absl::time
          absl::vlog_is_on
          sandbox2::client
          sandbox2::flags
          sandbox2::limits
          sandbox2::mounts
          sandbox2::namespace
          sandbox2::stack_trace
          sandbox2::util
          sapi::fileops
          sapi::file_helpers
          sapi::temp_file
          sapi::base
          sandbox2::version
  PUBLIC  absl::status
          absl::statusor
          absl::synchronization
          sandbox2::config_proto
          sandbox2::comms
          sandbox2::executor
          sandbox2::fork_client
          sandbox2::ipc
          sandbox2::network_proxy_client
          sandbox2::network_proxy_server
          sandbox2::notify
          sandbox2::policy
          sandbox2::result
          sandbox2::syscall
          sapi::thread
)

# sandboxed_api/sandbox2:monitor_ptrace
add_library(sandbox2_monitor_ptrace ${SAPI_LIB_TYPE}
  monitor_ptrace.cc
  monitor_ptrace.h
)
add_library(sandbox2::monitor_ptrace ALIAS sandbox2_monitor_ptrace)
target_link_libraries(sandbox2_monitor_ptrace
  PRIVATE absl::algorithm_container
          absl::cleanup
          absl::flat_hash_set
          absl::flags
          absl::log
          absl::status
          absl::statusor
          absl::str_format
          absl::strings
          absl::time
          absl::vlog_is_on
          sapi::base
          sapi::config
          sapi::fileops
          sapi::status
          sandbox2::client
          sandbox2::comms
          sandbox2::result
          sandbox2::sanitizer
          sandbox2::util
  PUBLIC absl::check
         absl::core_headers
         sandbox2::executor
         sandbox2::monitor_base
         sandbox2::notify
         sandbox2::pid_waiter
         sandbox2::policy
         sandbox2::regs
         sandbox2::syscall
         sapi::thread
         absl::synchronization
         absl::flat_hash_map
)

# sandboxed_api/sandbox2:monitor_unotify
add_library(sandbox2_monitor_unotify ${SAPI_LIB_TYPE}
  monitor_unotify.cc
  monitor_unotify.h
)
add_library(sandbox2::monitor_unotify ALIAS sandbox2_monitor_unotify)
target_link_libraries(sandbox2_monitor_unotify
  PRIVATE absl::algorithm_container
          absl::check
          absl::cleanup
          absl::core_headers
          absl::flags
          absl::flat_hash_set
          absl::log
          absl::optional
          absl::span
          absl::status
          absl::str_format
          absl::strings
          absl::time
          sapi::base
          sandbox2::bpf_evaluator
          sandbox2::client
          sandbox2::flags
          sandbox2::forkserver_proto
          sandbox2::seccomp_unotify
          sandbox2::util
          sapi::status
  PUBLIC sandbox2::executor
         sandbox2::monitor_base
         sandbox2::notify
         sandbox2::policy
         sandbox2::result
         sandbox2::sanitizer
         sapi::thread
         absl::statusor
         absl::synchronization
         sapi::fileops
)

# sandboxed_api/sandbox2:policybuilder
add_library(sandbox2_policybuilder ${SAPI_LIB_TYPE}
  policybuilder.cc
  policybuilder.h
)
add_library(sandbox2::policybuilder ALIAS sandbox2_policybuilder)
target_link_libraries(sandbox2_policybuilder
  PRIVATE absl::log
          absl::memory
          absl::status
          absl::status_macros
          sapi::base
          sapi::config
          sandbox2::bpf_helper
          sandbox2::namespace
          sandbox2::syscall
          sandbox2::allowlists_all_syscalls
          sandbox2::allowlists_map_exec
          sandbox2::allowlists_namespaces
          sandbox2::allowlists_seccomp_speculation
          sandbox2::allowlists_shared_ipc_namespace
          sandbox2::allowlists_speculative_store_bypass
          sandbox2::allowlists_trace_all_syscalls
          sandbox2::allowlists_unrestricted_networking
          sandbox2::allowlists_write_executable
          sapi::file_base
          sapi::fileops
  PUBLIC absl::check
         absl::flat_hash_set
         absl::optional
         absl::span
         absl::source_location
         absl::strings
         absl::statusor
         sandbox2::allowlists_enable_landlock
         sandbox2::forkserver_proto
         sandbox2::mounts
         sandbox2::network_proxy_filtering
         sandbox2::policy
)

# sandboxed_api/sandbox2:client
add_library(sandbox2_client ${SAPI_LIB_TYPE}
  client.cc
  client.h
)
add_library(sandbox2::client ALIAS sandbox2_client)
target_link_libraries(sandbox2_client
  PRIVATE absl::core_headers
          absl::strings
          absl::statusor
          absl::status_macros
          sandbox2::bpf_helper
          sandbox2::buffer
          sandbox2::config_proto
          sandbox2::policy
          sandbox2::sanitizer
          sandbox2::syscall
          sapi::base
          sapi::config
          sapi::fileops
          sapi::raw_logging
          sandbox2::version
  PUBLIC absl::flat_hash_map
         absl::status
         sandbox2::comms
         sandbox2::logsink
         sandbox2::network_proxy_client
)

# sandboxed_api/sandbox2:sanitizer
add_library(sandbox2_sanitizer ${SAPI_LIB_TYPE}
  sanitizer.cc
  sanitizer.h
)
add_library(sandbox2::sanitizer ALIAS sandbox2_sanitizer)
target_link_libraries(sandbox2_sanitizer
  PRIVATE absl::strings
          absl::time
          sandbox2::util
          sapi::fileops
          sapi::strerror
          sapi::raw_logging
          sapi::base
  PUBLIC absl::flat_hash_set
         absl::span
         absl::status
         absl::status_macros
         absl::statusor
)

# sandboxed_api/sandbox2:forkedprocess
add_library(sandbox2_forkedprocess ${SAPI_LIB_TYPE}
  forkedprocess.cc
  forkedprocess.h
)
add_library(sandbox2::forkedprocess ALIAS sandbox2_forkedprocess)
target_link_libraries(sandbox2_forkedprocess
  PRIVATE absl::core_headers
          absl::flat_hash_map
          absl::status
          absl::strings
          libcap::libcap
          sandbox2::bpf_helper
          sandbox2::client
          sandbox2::latency_stop_watch
          sandbox2::mounts
          sandbox2::namespace
          sandbox2::policy
          sandbox2::sanitizer
          sandbox2::setup_latency_breakdown
          sandbox2::syscall
          sandbox2::util
          sapi::base
          sapi::raw_logging
  PUBLIC sandbox2::comms
         sandbox2::forkserver_proto
         sapi::fileops
)

# sandboxed_api/sandbox2:forkserver
add_library(sandbox2_forkserver ${SAPI_LIB_TYPE}
  forkserver.cc
  forkserver.h
)
add_library(sandbox2::forkserver ALIAS sandbox2_forkserver)
target_link_libraries(sandbox2_forkserver
  PRIVATE absl::flags
          absl::status
          absl::statusor
          absl::strings
          libcap::libcap
          sandbox2::allowlists_enable_landlock
          sandbox2::comms
          sandbox2::flags
          sandbox2::forkedprocess
          sandbox2::forkserver_proto
          sandbox2::latency_stop_watch
          sandbox2::namespace
          sandbox2::setup_latency_breakdown
          sandbox2::util
          sapi::base
          sandbox2::version
  PUBLIC absl::core_headers
         absl::log
         sapi::fileops
)

# sandboxed_api/sandbox2:fork_client
add_library(sandbox2_fork_client ${SAPI_LIB_TYPE}
        fork_client.cc
        fork_client.h
)
add_library(sandbox2::fork_client ALIAS sandbox2_fork_client)
target_link_libraries(sandbox2_fork_client
  PRIVATE absl::flags
          absl::log
          absl::status
          sandbox2::flags
          sandbox2::flags
          sandbox2::forkserver_proto
          sandbox2::namespace
          sandbox2::setup_latency_breakdown
          sandbox2::util
  PUBLIC absl::core_headers
         absl::status_macros
         absl::statusor
         absl::strings
         absl::synchronization
         sandbox2::comms
         sapi::base
         sapi::fileops
)

# sandboxed_api/sandbox2:mounts
add_library(sandbox2_mounts ${SAPI_LIB_TYPE}
  mounts.cc
  mounts.h
)
add_library(sandbox2::mounts ALIAS sandbox2_mounts)
target_link_libraries(sandbox2_mounts
  PRIVATE absl::flat_hash_set
          absl::status_macros
          protobuf::libprotobuf
          sandbox2::library_resolver
          sapi::base
          sapi::file_base
          sapi::fileops
  PUBLIC absl::log
         absl::check
         absl::status
         absl::status_macros
         absl::statusor
         absl::strings
         sandbox2::mount_tree_proto
)

# sandboxed_api/sandbox2:namespace
add_library(sandbox2_namespace ${SAPI_LIB_TYPE}
  landlock.cc
  landlock.h
  namespace.cc
  namespace.h
)
add_library(sandbox2::namespace ALIAS sandbox2_namespace)
target_link_libraries(sandbox2_namespace
  PRIVATE absl::flags
          absl::strings
          sandbox2::flags
          sandbox2::util
          sapi::file_base
          sapi::fileops
          sapi::base
          sapi::raw_logging
          sandbox2::latency_stop_watch
  PUBLIC sandbox2::forkserver_proto
         sandbox2::mounts
         sandbox2::setup_latency_breakdown
)



# sandboxed_api/sandbox2:forkingclient
add_library(sandbox2_forkingclient ${SAPI_LIB_TYPE}
  forkingclient.cc
  forkingclient.h
)
add_library(sandbox2::forkingclient ALIAS sandbox2_forkingclient)
target_link_libraries(sandbox2_forkingclient
  PRIVATE absl::check
          absl::memory
          absl::log
          sandbox2::sanitizer
          sapi::base
  PUBLIC absl::core_headers
         sandbox2::client
         sandbox2::comms
         sandbox2::forkserver
)

# sandboxed_api/sandbox2:util
add_library(sandbox2_util ${SAPI_LIB_TYPE}
  util.cc
  util.h
)
add_library(sandbox2::util ALIAS sandbox2_util)
target_link_libraries(sandbox2_util
  PRIVATE absl::algorithm_container
          absl::core_headers
          absl::str_format
          absl::strings
          sapi::config
          sapi::file_base
          sapi::file_helpers
          sapi::fileops
          sapi::base
          sapi::raw_logging
  PUBLIC absl::log
         absl::span
         absl::status
         absl::status_macros
         absl::statusor
)
target_compile_options(sandbox2_util PRIVATE
  # The default is 16384, however we need to do a clone with a stack-allocated
  # buffer -- and PTHREAD_STACK_MIN/kPthreadStackMin also is 16384, so we need
  # a bit more.
  -Wframe-larger-than=17000
)

# sandboxed_api/sandbox2:util_c
add_library(sandbox2_util_c ${SAPI_LIB_TYPE}
  util_c.cc
  util_c.h
)
add_library(sandbox2::util_c ALIAS sandbox2_util_c)
target_link_libraries(sandbox2_util_c
  PRIVATE absl::statusor
          absl::log
          sandbox2::util
          sapi::base
)

# sandboxed_api/sandbox2:buffer
add_library(sandbox2_buffer ${SAPI_LIB_TYPE}
  buffer.cc
  buffer.h
)
add_library(sandbox2::buffer ALIAS sandbox2_buffer)
target_link_libraries(sandbox2_buffer
  PRIVATE absl::config
          absl::memory
          absl::status
          absl::status_macros
          absl::strings
          sapi::base
          sandbox2::util
  PUBLIC absl::core_headers
         absl::statusor
         sapi::fileops
)

# sandboxed_api/sandbox2:forkserver_proto
sapi_protobuf_generate_cpp(_sandbox2_forkserver_pb_h _sandbox2_forkserver_pb_cc
  forkserver.proto
)
add_library(sandbox2_forkserver_proto ${SAPI_LIB_TYPE}
  ${_sandbox2_forkserver_pb_cc}
  ${_sandbox2_forkserver_pb_h}
)
add_library(sandbox2::forkserver_proto ALIAS sandbox2_forkserver_proto)
target_link_libraries(sandbox2_forkserver_proto PRIVATE
  protobuf::libprotobuf
  sandbox2::mount_tree_proto
  sapi::base
)

# sandboxed_api/sandbox2:mount_tree_proto
sapi_protobuf_generate_cpp(_sandbox2_mount_tree_pb_h _sandbox2_mount_tree_pb_cc
  mount_tree.proto
)
add_library(sandbox2_mount_tree_proto ${SAPI_LIB_TYPE}
  ${_sandbox2_mount_tree_pb_cc}
  ${_sandbox2_mount_tree_pb_h}
)
add_library(sandbox2::mount_tree_proto ALIAS sandbox2_mount_tree_proto)
target_link_libraries(sandbox2_mount_tree_proto PRIVATE
  protobuf::libprotobuf
  sapi::base
)

# sandboxed_api/sandbox2:config_proto
sapi_protobuf_generate_cpp(_sandbox2_config_pb_h _sandbox2_config_pb_cc
  config.proto
)
add_library(sandbox2_config_proto ${SAPI_LIB_TYPE}
  ${_sandbox2_config_pb_cc}
  ${_sandbox2_config_pb_h}
)
add_library(sandbox2::config_proto ALIAS sandbox2_config_proto)
target_link_libraries(sandbox2_config_proto PRIVATE
  protobuf::libprotobuf
  sapi::base
)

# sandboxed_api/sandbox2:comms
add_library(sandbox2_comms ${SAPI_LIB_TYPE}
  comms.cc
  comms.h
)
add_library(sandbox2::comms ALIAS sandbox2_comms)
target_link_libraries(sandbox2_comms
  PRIVATE absl::cleanup
          absl::cord
          absl::log
          absl::status
          absl::statusor
          absl::str_format
          absl::strings
          sandbox2::asynchronous_byte_transport
          sandbox2::potentially_blocking_region
          sandbox2::util
          sapi::base
          sapi::raw_logging
          sapi::status_proto
  PUBLIC absl::core_headers
         absl::span
         absl::status
         absl::status_macros
         protobuf::libprotobuf
         sapi::fileops
         sapi::status
)

# sandboxed_api/sandbox2:flags
add_library(sandbox2_flags ${SAPI_LIB_TYPE}
  flags.cc
  flags.h
)
add_library(sandbox2::flags ALIAS sandbox2_flags)
target_link_libraries(sandbox2_flags
  PRIVATE absl::flags
          absl::strings
          absl::time
          sapi::base
)

file(GLOB_RECURSE SANDBOX2_SOURCES
  RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
  "*.cc"
  "*.h"
)
list(FILTER SANDBOX2_SOURCES EXCLUDE REGEX ".*_test\\.cc$")
list(FILTER SANDBOX2_SOURCES EXCLUDE REGEX "^testcases/.*")
list(FILTER SANDBOX2_SOURCES EXCLUDE REGEX "^version\\..*")

set(SANDBOX2_SOURCES_ABS "")
foreach(FILE ${SANDBOX2_SOURCES})
  list(APPEND SANDBOX2_SOURCES_ABS "${CMAKE_CURRENT_SOURCE_DIR}/${FILE}")
endforeach()

string(REPLACE ";" " " SANDBOX2_SOURCES_STR "${SANDBOX2_SOURCES_ABS}")

# version library
add_library(sandbox2_version STATIC
  version.cc
  version.h
)
add_library(sandbox2::version ALIAS sandbox2_version)
target_link_libraries(sandbox2_version
  PUBLIC absl::strings
  absl::status
  absl::statusor
  PRIVATE sapi::base)

# sandboxed_api/sandbox2:setup_latency_breakdown
add_library(sandbox2_setup_latency_breakdown STATIC
  setup_latency_breakdown.cc
  setup_latency_breakdown.h
)
add_library(sandbox2::setup_latency_breakdown ALIAS sandbox2_setup_latency_breakdown)
target_link_libraries(sandbox2_setup_latency_breakdown
  PRIVATE sapi::base
  PUBLIC sandbox2::comms
         sapi::raw_logging
         absl::time
)

# sandboxed_api/sandbox2:latency_stop_watch
add_library(sandbox2_latency_stop_watch STATIC
  latency_stop_watch.cc
  latency_stop_watch.h
)
add_library(sandbox2::latency_stop_watch ALIAS sandbox2_latency_stop_watch)
target_link_libraries(sandbox2_latency_stop_watch
  PRIVATE sapi::base
  PUBLIC absl::time
)

if(BUILD_TESTING AND SAPI_BUILD_TESTING)
  add_subdirectory(testcases)

  # sandboxed_api/sandbox2:regs_test
  add_executable(sandbox2_regs_test
    regs_test.cc
  )
  set_target_properties(sandbox2_regs_test PROPERTIES
    OUTPUT_NAME regs_test
  )
  target_link_libraries(sandbox2_regs_test PRIVATE
    absl::check
    absl::status
    absl::status_matchers
    absl::statusor
    sapi::config
    sandbox2::bpf_helper
    sandbox2::regs
    sandbox2::sanitizer
    sandbox2::syscall
    sandbox2::util
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_regs_test)

  # sandboxed_api/sandbox2:syscall_test
  add_executable(sandbox2_syscall_test
    syscall_test.cc
  )
  set_target_properties(sandbox2_syscall_test PROPERTIES
    OUTPUT_NAME syscall_test
  )
  target_link_libraries(sandbox2_syscall_test PRIVATE
    absl::status
    absl::status_matchers
    absl::strings
    sapi::config
    sandbox2::syscall
    sapi::test_main
    sapi::testing
  )
  gtest_discover_tests_xcompile(sandbox2_syscall_test)

  # sandboxed_api/sandbox2:mounts_test
  add_executable(sandbox2_mounts_test
    mounts_test.cc
  )
  set_target_properties(sandbox2_mounts_test PROPERTIES
    OUTPUT_NAME mounts_test
  )
  add_dependencies(sandbox2_mounts_test
    sandbox2::testcase_minimal_dynamic
  )
  target_link_libraries(sandbox2_mounts_test PRIVATE
    absl::hash
    absl::hash_testing
    absl::status
    absl::strings
    sapi::file_base
    sandbox2::mounts
    sandbox2::mount_tree_proto
    sapi::temp_file
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_mounts_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:namespace_test
  add_executable(sandbox2_namespace_test
    namespace_test.cc
  )
  set_target_properties(sandbox2_namespace_test PROPERTIES
    OUTPUT_NAME namespace_test
  )
  add_dependencies(sandbox2_namespace_test
    sandbox2::testcase_namespace
  )
  target_link_libraries(sandbox2_namespace_test PRIVATE
    absl::check
    absl::status
    absl::status_matchers
    absl::statusor
    absl::strings
    sandbox2::allowlists_all_syscalls
    sandbox2::allowlists_mount_propagation
    sandbox2::allowlists_unrestricted_networking
    sandbox2::allowlists_namespaces
    sandbox2::allowlists_shared_ipc_namespace
    sandbox2::allowlists_write_executable
    sapi::fileops
    sandbox2::namespace
    sandbox2::sandbox2
    sapi::testing
    sapi::temp_file
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_namespace_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:buffer_test
  add_executable(sandbox2_buffer_test
    buffer_test.cc
  )
  set_target_properties(sandbox2_buffer_test PROPERTIES
    OUTPUT_NAME buffer_test
  )
  add_dependencies(sandbox2_buffer_test
    sandbox2::testcase_buffer
  )
  target_link_libraries(sandbox2_buffer_test PRIVATE
    sandbox2::buffer
    sandbox2::sandbox2
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_buffer_test PROPERTIES
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:comms_test_proto
  sapi_protobuf_generate_cpp(
    _sandbox2_comms_test_pb_h _sandbox2_comms_test_pb_cc
    comms_test.proto
  )
  add_library(sandbox2_comms_test_proto ${SAPI_LIB_TYPE}
    ${_sandbox2_comms_test_pb_cc}
    ${_sandbox2_comms_test_pb_h}
  )
  add_library(sandbox2::comms_test_proto ALIAS sandbox2_comms_test_proto)
  target_link_libraries(sandbox2_comms_test_proto
    PRIVATE sapi::base
    PUBLIC protobuf::libprotobuf
  )

  # sandboxed_api/sandbox2:comms_test
  add_executable(sandbox2_comms_test
    comms_test.cc
  )
  target_link_libraries(sandbox2_comms_test PRIVATE
    absl::check
    absl::fixed_array
    absl::log
    absl::span
    absl::strings
    absl::synchronization
    absl::time
    benchmark
    sandbox2::comms
    sandbox2::comms_test_proto
    sandbox2::sanitizer
    sapi::file_base
    sapi::temp_file
    sapi::testing
    sapi::test_main
    sapi::thread
  )
  gtest_discover_tests_xcompile(sandbox2_comms_test)

  # sandboxed_api/sandbox2:forkserver_test
  add_executable(sandbox2_forkserver_test
    forkserver_test.cc
    global_forkclient.h
  )
  set_target_properties(sandbox2_forkserver_test PROPERTIES
    OUTPUT_NAME forkserver_test
  )
  add_dependencies(sandbox2_forkserver_test
    sandbox2::testcase_sendrecv
  )
  target_link_libraries(sandbox2_forkserver_test PRIVATE
    absl::check
    absl::strings
    sandbox2::comms
    sandbox2::fork_client
    sandbox2::forkingclient
    sandbox2::forkserver
    sandbox2::forkserver_proto
    sandbox2::sandbox2
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_forkserver_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:limits_test
  add_executable(sandbox2_limits_test
    limits_test.cc
  )
  set_target_properties(sandbox2_limits_test PROPERTIES
    OUTPUT_NAME limits_test
  )
  add_dependencies(sandbox2_limits_test
    sandbox2::testcase_limits
    sandbox2::testcase_minimal
  )
  target_link_libraries(sandbox2_limits_test PRIVATE
    sandbox2::bpf_helper
    sapi::config
    sandbox2::limits
    sandbox2::sandbox2
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_limits_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:notify_test
  add_executable(sandbox2_notify_test
    notify_test.cc
  )
  set_target_properties(sandbox2_notify_test PROPERTIES
    OUTPUT_NAME notify_test
  )
  add_dependencies(sandbox2_notify_test
    sandbox2::allowlists_all_syscalls
    sandbox2::allowlists_namespaces
    sandbox2::testcase_minimal
    sandbox2::testcase_personality
    sandbox2::testcase_pidcomms
    sandbox2::testcase_vfork
  )
  target_link_libraries(sandbox2_notify_test PRIVATE
    absl::status_matchers
    absl::status
    absl::strings
    sandbox2::comms
    sandbox2::regs
    sandbox2::sandbox2
    sandbox2::allowlists_trace_all_syscalls
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_notify_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:policy_test
  add_executable(sandbox2_policy_test
    policy_test.cc
  )
  set_target_properties(sandbox2_policy_test PROPERTIES
    OUTPUT_NAME policy_test
  )
  add_dependencies(sandbox2_policy_test
    sandbox2::testcase_add_policy_on_syscalls
    sandbox2::testcase_execveat
    sandbox2::testcase_malloc_system
    sandbox2::testcase_mmap
    sandbox2::testcase_minimal
    sandbox2::testcase_minimal_dynamic
    sandbox2::testcase_policy
    sandbox2::testcase_posix_timers
  )
  target_link_libraries(sandbox2_policy_test PRIVATE
    absl::span
    absl::status_matchers
    absl::strings
    absl::time
    sandbox2::allowlists_all_syscalls
    sandbox2::allowlists_seccomp_speculation
    sandbox2::allowlists_speculative_store_bypass
    sandbox2::bpf_helper
    sapi::config
    sandbox2::sandbox2
    sandbox2::seccomp_unotify
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_policy_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:sandbox2_test
  add_executable(sandbox2_sandbox2_test
    sandbox2_test.cc
  )
  set_target_properties(sandbox2_sandbox2_test PROPERTIES
    OUTPUT_NAME sandbox2_test
  )
  add_dependencies(sandbox2_sandbox2_test
    sandbox2::testcase_abort
    sandbox2::testcase_custom_fork
    sandbox2::testcase_main_thread_exit
    sandbox2::testcase_malformed_version
    sandbox2::testcase_minimal
    sandbox2::testcase_pthreads
    sandbox2::testcase_sendrecv
    sandbox2::testcase_sleep
    sandbox2::testcase_tsync
    sandbox2::testcase_tsync_spawning_threads
  )
  target_link_libraries(sandbox2_sandbox2_test PRIVATE
    absl::check
    absl::cleanup
    absl::log_severity
    absl::log
    absl::log_globals
    absl::scoped_mock_log
    absl::flags
    absl::status
    absl::statusor
    absl::strings
    absl::synchronization
    absl::time
    benchmark
    sapi::config
    sandbox2::allowlists_all_syscalls
    sandbox2::allowlists_enable_landlock
    sandbox2::allowlists_namespaces
    sandbox2::allowlists_unrestricted_networking
    sandbox2::comms
    sandbox2::flags
    sandbox2::fork_client
    sandbox2::global_forkserver
    sandbox2::sandbox2
    sapi::file_base
    sapi::file_helpers
    sapi::fileops
    sapi::temp_file
    sapi::testing
    sapi::test_main
    sapi::thread
  )
  gtest_discover_tests_xcompile(sandbox2_sandbox2_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:sanitizer_test
  add_executable(sandbox2_sanitizer_test
    sanitizer_test.cc
  )
  set_target_properties(sandbox2_sanitizer_test PROPERTIES
    OUTPUT_NAME sanitizer_test
  )
  add_dependencies(sandbox2_sanitizer_test
    sandbox2::testcase_sanitizer
    sandbox2::testcase_close_fds
  )
  target_link_libraries(sandbox2_sanitizer_test PRIVATE
    absl::status_matchers
    absl::strings
    sandbox2::bpf_helper
    sandbox2::client
    sandbox2::comms
    sandbox2::sandbox2
    sandbox2::sanitizer
    sapi::testing
    sandbox2::util
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_sanitizer_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:util_test
  add_executable(sandbox2_util_test
    util_test.cc
  )
  set_target_properties(sandbox2_util_test PROPERTIES
    OUTPUT_NAME util_test
  )
  add_dependencies(sandbox2_sandbox2_test
    sandbox2::testcase_util_communicate
  )
  target_link_libraries(sandbox2_util_test PRIVATE
    sandbox2::util
    absl::status
    absl::statusor
    absl::strings
    absl::check
    absl::cleanup
    absl::span
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_util_test)

  # sandboxed_api/sandbox2:stack_trace_test
  add_executable(sandbox2_stack_trace_test
    stack_trace_test.cc
  )
  set_target_properties(sandbox2_stack_trace_test PROPERTIES
    OUTPUT_NAME stack_trace_test
  )
  add_dependencies(sandbox2_stack_trace_test
    sandbox2::testcase_symbolize
  )
  target_link_libraries(sandbox2_stack_trace_test PRIVATE
    absl::algorithm
    absl::check
    absl::flags
    absl::log_severity
    absl::scoped_mock_log
    absl::status
    absl::status_macros
    absl::status_matchers
    absl::strings
    absl::time
    sandbox2::allowlists_all_syscalls
    sandbox2::allowlists_enable_landlock
    sandbox2::allowlists_namespaces
    sandbox2::comms
    sandbox2::flags
    sandbox2::fork_client
    sandbox2::global_forkserver
    sandbox2::namespace
    sandbox2::sandbox2
    sandbox2::stack_trace
    sandbox2::unwind
    sandbox2::util
    sapi::fileops
    sapi::file_helpers
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_stack_trace_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:ipc_test
  add_executable(sandbox2_ipc_test
    ipc_test.cc
  )
  set_target_properties(sandbox2_ipc_test PROPERTIES
    OUTPUT_NAME ipc_test
  )
  add_dependencies(sandbox2_ipc_test
    sandbox2::testcase_ipc
  )
  target_link_libraries(sandbox2_ipc_test PRIVATE
    sandbox2::comms
    sandbox2::ipc
    sandbox2::sandbox2
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_ipc_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:policybuilder_test
  add_executable(sandbox2_policybuilder_test
    policybuilder_test.cc
  )
  set_target_properties(sandbox2_policybuilder_test PROPERTIES
    OUTPUT_NAME policybuilder_test
  )
  target_link_libraries(sandbox2_policybuilder_test
    PRIVATE absl::status_matchers
            absl::strings
            absl::log
            absl::status
            absl::statusor
            sandbox2::allowlists_all_syscalls
            sandbox2::allowlists_enable_landlock
            sandbox2::allowlists_mount_propagation
            sandbox2::allowlists_namespaces
            sandbox2::allowlists_unrestricted_networking
            sandbox2::allowlists_write_executable
            sandbox2::bpf_evaluator
            sandbox2::bpf_helper
            sandbox2::forkserver_proto
            sandbox2::mounts
            sandbox2::mount_tree_proto
            sandbox2::namespace
            sandbox2::policy
            sandbox2::policybuilder
            sandbox2::syscall
            sapi::file_base
            sapi::fileops
            sapi::testing
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_policybuilder_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:bpfdisassembler_test
  add_executable(sandbox2_bpfdisassembler_test
    bpfdisassembler_test.cc
  )
  set_target_properties(sandbox2_bpfdisassembler_test PROPERTIES
    OUTPUT_NAME bpfdisassembler_test
  )
  target_link_libraries(sandbox2_bpfdisassembler_test
    PRIVATE sandbox2::bpfdisassembler
            sandbox2::bpf_helper
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_bpfdisassembler_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

# sandboxed_api/sandbox2:bpf_evaluator_test
  add_executable(sandbox2_bpf_evaluator_test
    bpf_evaluator_test.cc
  )
  set_target_properties(sandbox2_bpf_evaluator_test PROPERTIES
    OUTPUT_NAME bpf_evaluator_test
  )
  target_link_libraries(sandbox2_bpf_evaluator_test
    PRIVATE sandbox2::bpf_evaluator
            sandbox2::bpf_helper
            absl::status
            absl::status_matchers
            sapi::testing
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_bpf_evaluator_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:network_proxy_test
  add_executable(sandbox2_network_proxy_test
    network_proxy_test.cc
  )
  set_target_properties(sandbox2_network_proxy_test PROPERTIES
    OUTPUT_NAME network_proxy_test
  )
  target_link_libraries(sandbox2_network_proxy_test
    PRIVATE absl::status
            absl::time
            sandbox2::sandbox2
            sandbox2::network_proxy_testing
            sapi::fileops
            sapi::testing
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_network_proxy_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:landlock_test
  add_executable(sandbox2_landlock_test
    landlock_test.cc
  )
  set_target_properties(sandbox2_landlock_test PROPERTIES
    OUTPUT_NAME landlock_test
  )
  add_dependencies(sandbox2_landlock_test
    sandbox2::testcase_custom_fork
    sandbox2::testcase_namespace
    sandbox2::testcase_pthreads
  )
  target_link_libraries(sandbox2_landlock_test PRIVATE
    absl::check
    absl::cleanup
    absl::status
    absl::status_matchers
    absl::strings
    absl::time
    sandbox2::allowlists_unrestricted_networking
    sandbox2::allowlists_write_executable
    sandbox2::comms
    sandbox2::allowlists_enable_landlock
    sandbox2::fork_client
    sandbox2::global_forkserver
    sandbox2::namespace
    sandbox2::sandbox2
    sandbox2::util
    sapi::file_base
    sapi::file_helpers
    sapi::fileops
    sapi::temp_file
    sapi::testing
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_landlock_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:latency_stop_watch_test
  add_executable(sandbox2_latency_stop_watch_test
    latency_stop_watch_test.cc
  )
  set_target_properties(sandbox2_latency_stop_watch_test PROPERTIES
    OUTPUT_NAME latency_stop_watch_test
  )
  target_link_libraries(sandbox2_latency_stop_watch_test
    PRIVATE sandbox2::latency_stop_watch
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_latency_stop_watch_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:result_test
  add_executable(sandbox2_result_test
    result_test.cc
  )
  set_target_properties(sandbox2_result_test PROPERTIES
    OUTPUT_NAME result_test
  )
  target_link_libraries(sandbox2_result_test PRIVATE
    absl::status
    absl::status_matchers
    sandbox2::result
    sandbox2::syscall
    sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_result_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:global_forkclient_test
  add_executable(sandbox2_global_forkclient_test
    global_forkclient_test.cc
  )
  set_target_properties(sandbox2_global_forkclient_test PROPERTIES
    OUTPUT_NAME global_forkclient_test
  )
  target_link_libraries(sandbox2_global_forkclient_test
    PRIVATE sandbox2::comms
            sandbox2::fork_client
            sandbox2::forkserver_proto
            sandbox2::global_forkserver
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_global_forkclient_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )

  # sandboxed_api/sandbox2:global_forkclient_lib_ctor_test
  add_executable(sandbox2_global_forkclient_lib_ctor_test
    global_forkclient_lib_ctor_test.cc
  )
  set_target_properties(sandbox2_global_forkclient_lib_ctor_test PROPERTIES
    OUTPUT_NAME global_forkclient_lib_ctor_test
  )
  target_link_libraries(sandbox2_global_forkclient_lib_ctor_test
    PRIVATE sandbox2::global_forkserver
            sandbox2::start_global_forkserver_lib_constructor
            sapi::test_main
  )
  gtest_discover_tests_xcompile(sandbox2_global_forkclient_lib_ctor_test PROPERTIES
    ENVIRONMENT "TEST_TMPDIR=/tmp"
    ENVIRONMENT "TEST_SRCDIR=${PROJECT_BINARY_DIR}"
  )
endif()

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/sandbox2.pc.in"
  "${PROJECT_BINARY_DIR}/sandbox2.pc"
  @ONLY
)

install(FILES "${PROJECT_BINARY_DIR}/sandbox2.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
