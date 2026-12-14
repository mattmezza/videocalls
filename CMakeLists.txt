cmake_minimum_required(VERSION 3.22)
project(videocalls LANGUAGES C CXX)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
include(CTest)
find_package(Threads REQUIRED)
find_package(OpenSSL 3 REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(VC_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps" CACHE PATH "Verified dependency sources from make deps")
set(VC_VERSION "0.1.0-dev" CACHE STRING "Version reported by the binary")
option(VC_FULL_STATIC "Link the executable including libc statically" OFF)
option(VC_LINK_MAP "Write a linker map for the production dependency audit" OFF)
option(VC_SANITIZE "Enable ASan and UBSan for videocalls sources" OFF)

set(CMAKE_DISABLE_FIND_PACKAGE_ZLIB ON)
set(LIBRE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
foreach(feature REM BFCP PCP RTMP SIP)
    set(USE_${feature} OFF CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${VC_DEPS}/re" re EXCLUDE_FROM_ALL)

set(ENABLE_OPENSSL ON CACHE BOOL "" FORCE)
set(LIBSRTP_TEST_APPS OFF CACHE BOOL "" FORCE)
add_subdirectory("${VC_DEPS}/srtp" srtp EXCLUDE_FROM_ALL)

set(EVENT__LIBRARY_TYPE STATIC CACHE STRING "" FORCE)
foreach(feature BENCHMARK TESTS REGRESS SAMPLES)
    set(EVENT__DISABLE_${feature} ON CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${VC_DEPS}/libevent" event EXCLUDE_FROM_ALL)
# Libevent exports its OpenSSL include directory without a build qualifier.
# Its package is never installed by videocalls.
get_target_property(event_includes event_openssl_static INTERFACE_INCLUDE_DIRECTORIES)
list(REMOVE_ITEM event_includes "${OPENSSL_INCLUDE_DIR}")
set_property(TARGET event_openssl_static PROPERTY INTERFACE_INCLUDE_DIRECTORIES "${event_includes}")

add_library(vc_sqlite STATIC "${VC_DEPS}/sqlite/sqlite3.c")
target_compile_definitions(vc_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0 SQLITE_DEFAULT_MEMSTATUS=0)
target_include_directories(vc_sqlite PUBLIC "${VC_DEPS}/sqlite")
add_library(vc_json STATIC "${VC_DEPS}/json/cJSON.c")
target_include_directories(vc_json PUBLIC "${VC_DEPS}/json")
target_compile_definitions(vc_json PRIVATE CJSON_NESTING_LIMIT=32)

# Build only the upstream TURN server and its required libraries. The
# entry point is called after exec, with its own signal handlers and reactor.
set(turn "${VC_DEPS}/coturn/src")
set(turn_sources
    apps/common/apputils.c apps/common/ns_turn_utils.c apps/common/stun_buffer.c
    client/ns_turn_ioaddr.c client/ns_turn_msg_addr.c client/ns_turn_msg.c
    server/ns_turn_allocation.c server/ns_turn_maps_rtcp.c server/ns_turn_maps.c server/ns_turn_server.c
    apps/relay/mainrelay.c apps/relay/netengine.c apps/relay/libtelnet.c
    apps/relay/turn_admin_server.c apps/relay/tls_listener.c apps/relay/dtls_listener.c
    apps/relay/ns_ioalib_engine_impl.c apps/relay/turn_ports.c apps/relay/http_server.c
    apps/relay/acme.c apps/relay/userdb.c apps/relay/dbdrivers/dbdriver.c
    apps/relay/prom_server.c apps/relay/dbdrivers/dbd_redis.c)
list(TRANSFORM turn_sources PREPEND "${turn}/")
add_library(vc_turn STATIC ${turn_sources})
target_include_directories(vc_turn PRIVATE "${turn}" "${turn}/client" "${turn}/server" "${turn}/apps/common")
target_compile_definitions(vc_turn PRIVATE _GNU_SOURCE main=vc_coturn_main
    udp_send=vc_turn_udp_send base64_encode=vc_turn_base64_encode base64_decode=vc_turn_base64_decode
    stun_addr_decode=vc_turn_stun_addr_decode stun_addr_encode=vc_turn_stun_addr_encode TURN_NO_SQLITE
    TURN_NO_PQ TURN_NO_MYSQL TURN_NO_MONGO TURN_NO_HIREDIS TURN_NO_SYSTEMD TURN_NO_PROMETHEUS TURN_NO_SCTP)
target_compile_options(vc_turn PRIVATE -Wno-deprecated-declarations)
target_link_libraries(vc_turn PRIVATE event_core event_extra event_openssl event_pthreads OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

set(assets demo/index.html demo/demo.mjs demo/call.css sdk/videocalls.mjs sdk/videocalls.d.ts
    sdk/background-effects.mjs sdk/background-effects.d.ts demo/background-controls.mjs licenses/background-effects.txt
    sdk/background-segmenter.mjs sdk/background-gpu.mjs)
list(TRANSFORM assets PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
list(APPEND assets "${VC_DEPS}/tfjs/tf.fesm.min.js"
    "${VC_DEPS}/selfie-landscape/model.json" "${VC_DEPS}/selfie-landscape/group1-shard1of1.bin"
    "${VC_DEPS}/tfjs-wasm/tf-backend-wasm.es2017.min.js" "${VC_DEPS}/tfjs-wasm/tfjs-backend-wasm-simd.wasm")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/assets.c"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed.py"
        "${CMAKE_CURRENT_BINARY_DIR}/assets.c" ${assets}
    DEPENDS scripts/embed.py ${assets}
    VERBATIM)

add_executable(videocalls src/main.c src/config.c src/control.c src/transport.c src/media.c src/http.c src/relay.c
    "${CMAKE_CURRENT_BINARY_DIR}/assets.c")
target_include_directories(videocalls PRIVATE src)
target_compile_features(videocalls PRIVATE c_std_17)
set_target_properties(videocalls PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(videocalls PRIVATE -Wall -Wextra -Wformat=2 -Wshadow -Wstrict-prototypes)
target_compile_definitions(videocalls PRIVATE _GNU_SOURCE USE_TLS $<$<BOOL:${HAVE_THREADS}>:HAVE_THREADS> VC_VERSION="${VC_VERSION}")
target_link_libraries(videocalls PRIVATE re srtp2 vc_turn vc_json vc_sqlite OpenSSL::SSL OpenSSL::Crypto Threads::Threads m)
if(VC_FULL_STATIC)
    target_link_options(videocalls PRIVATE -static)
endif()
if(VC_LINK_MAP)
    target_link_options(videocalls PRIVATE "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/videocalls.link.map")
endif()
if(VC_SANITIZE)
    target_compile_options(videocalls PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(videocalls PRIVATE -fsanitize=address,undefined)
endif()
if(BUILD_TESTING)
    add_executable(videocalls_rtp_test tests/rtp.c)
    target_include_directories(videocalls_rtp_test PRIVATE src)
    add_test(NAME rtp COMMAND videocalls_rtp_test)
    add_test(NAME integration COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.py" $<TARGET_FILE:videocalls>)
endif()
