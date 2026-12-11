set(RBC_REMOTE_APIS "${PROJECT_SOURCE_DIR}/.deps/remote-apis" CACHE PATH "Pinned remote-apis checkout")
set(RBC_GOOGLEAPIS "${PROJECT_SOURCE_DIR}/.deps/googleapis" CACHE PATH "Pinned googleapis checkout")
find_package(Git REQUIRED)
file(READ "${PROJECT_SOURCE_DIR}/dependencies.lock.json" SOURCE_PINS)
foreach(DEPENDENCY IN ITEMS remote_apis googleapis)
  string(JSON EXPECTED_COMMIT GET "${SOURCE_PINS}" "${DEPENDENCY}_commit")
  if(DEPENDENCY STREQUAL "remote_apis")
    set(CHECKOUT "${RBC_REMOTE_APIS}")
  else()
    set(CHECKOUT "${RBC_GOOGLEAPIS}")
  endif()
  execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CHECKOUT}" rev-parse HEAD
    OUTPUT_VARIABLE ACTUAL_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE GIT_RESULT)
  if(NOT GIT_RESULT EQUAL 0 OR NOT ACTUAL_COMMIT STREQUAL EXPECTED_COMMIT)
    message(FATAL_ERROR "${DEPENDENCY} must be checked out at ${EXPECTED_COMMIT}. Run tools/bootstrap.sh.")
  endif()
  execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CHECKOUT}" diff --quiet HEAD
    RESULT_VARIABLE DIRTY_RESULT)
  if(NOT DIRTY_RESULT EQUAL 0)
    message(FATAL_ERROR "${DEPENDENCY} contains modified tracked files; pinned protocol sources are required.")
  endif()
endforeach()
set(PROTO_OUTPUT "${PROJECT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${PROTO_OUTPUT}")
set(PROTO_FILES
  rbc/control.proto
  build/bazel/semver/semver.proto
  build/bazel/remote/execution/v2/remote_execution.proto
  google/api/annotations.proto
  google/api/http.proto
  google/api/client.proto
  google/api/launch_stage.proto
  google/api/field_behavior.proto
  google/longrunning/operations.proto
  google/rpc/status.proto
  google/rpc/code.proto
  google/bytestream/bytestream.proto)

# Obtain the well-known protobuf definitions from the same installation as protoc.
get_target_property(PROTO_INCLUDE protobuf::libprotobuf INTERFACE_INCLUDE_DIRECTORIES)
set(PROTO_INCLUDE_ARGS)
foreach(DIRECTORY IN LISTS PROTO_INCLUDE)
  if(IS_DIRECTORY "${DIRECTORY}")
    list(APPEND PROTO_INCLUDE_ARGS "-I${DIRECTORY}")
  endif()
endforeach()
set(PROTO_SOURCES)
foreach(PROTO IN LISTS PROTO_FILES)
  if(EXISTS "${RBC_REMOTE_APIS}/${PROTO}")
    set(INPUT "${RBC_REMOTE_APIS}/${PROTO}")
  elseif(EXISTS "${PROJECT_SOURCE_DIR}/proto/${PROTO}")
    set(INPUT "${PROJECT_SOURCE_DIR}/proto/${PROTO}")
  else()
    set(INPUT "${RBC_GOOGLEAPIS}/${PROTO}")
  endif()
  if(NOT EXISTS "${INPUT}")
    message(FATAL_ERROR "Missing ${INPUT}. Run tools/bootstrap.sh first.")
  endif()
  string(REPLACE ".proto" ".pb.cc" PB_SOURCE "${PROTO}")
  string(REPLACE ".proto" ".pb.h" PB_HEADER "${PROTO}")
  string(REPLACE ".proto" ".grpc.pb.cc" GRPC_SOURCE "${PROTO}")
  string(REPLACE ".proto" ".grpc.pb.h" GRPC_HEADER "${PROTO}")
  add_custom_command(
    OUTPUT "${PROTO_OUTPUT}/${PB_SOURCE}" "${PROTO_OUTPUT}/${PB_HEADER}"
           "${PROTO_OUTPUT}/${GRPC_SOURCE}" "${PROTO_OUTPUT}/${GRPC_HEADER}"
    COMMAND protobuf::protoc
    ARGS "-I${PROJECT_SOURCE_DIR}/proto" "-I${RBC_REMOTE_APIS}" "-I${RBC_GOOGLEAPIS}" ${PROTO_INCLUDE_ARGS}
      "--cpp_out=${PROTO_OUTPUT}" "--grpc_out=${PROTO_OUTPUT}"
      "--plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>" "${INPUT}"
    DEPENDS "${INPUT}" protobuf::protoc gRPC::grpc_cpp_plugin
    VERBATIM)
  list(APPEND PROTO_SOURCES "${PROTO_OUTPUT}/${PB_SOURCE}" "${PROTO_OUTPUT}/${GRPC_SOURCE}")
endforeach()
add_library(rbc_protos ${PROTO_SOURCES})
target_include_directories(rbc_protos PUBLIC "${PROTO_OUTPUT}")
target_link_libraries(rbc_protos PUBLIC protobuf::libprotobuf gRPC::grpc++)
