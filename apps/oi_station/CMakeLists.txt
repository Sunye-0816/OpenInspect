# 检测服务 oi_station（任务 022），接口见 docs/api/service-api.md。
# cpp-httplib 和 nlohmann/json 带源码放在 third_party/，按登记只给本程序和它的测试用
# （third_party/dependencies.json）。
find_package(Threads REQUIRED)

# 两个库都只有头文件。作为系统头文件目录导出：它们自己的警告不受本项目警告即错误的影响。
add_library(oi_station_third_party INTERFACE)
target_include_directories(oi_station_third_party SYSTEM INTERFACE
  ${PROJECT_SOURCE_DIR}/third_party/cpp-httplib
  ${PROJECT_SOURCE_DIR}/third_party/nlohmann_json)
target_link_libraries(oi_station_third_party INTERFACE Threads::Threads)
if(WIN32)
  # cpp-httplib 用 Winsock。
  target_link_libraries(oi_station_third_party INTERFACE ws2_32)
endif()
if(TARGET oi::openssl)
  # HTTPS（任务 039）。这个宏改变 httplib.h 里的类，包含它的文件要全都一样，所以跟着头文件一起导出。
  target_compile_definitions(oi_station_third_party INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
  target_link_libraries(oi_station_third_party INTERFACE oi::openssl)
  if(WIN32)
    target_link_libraries(oi_station_third_party INTERFACE crypt32)
  elseif(APPLE)
    # cpp-httplib 从钥匙串取系统信任的根证书。
    target_link_libraries(oi_station_third_party INTERFACE
      "-framework CoreFoundation" "-framework CFNetwork" "-framework Security")
  endif()
endif()

# Monocypher（账号文件的 Argon2id 密码哈希）。上游支持按 C++ 编译并放进命名空间，这样根项目
# 不用启用 C 语言，符号也不会和别的库里的 Monocypher 冲突。
set(oi_monocypher_source ${PROJECT_SOURCE_DIR}/third_party/monocypher/src/monocypher.c)
set_source_files_properties(${oi_monocypher_source} PROPERTIES LANGUAGE CXX)
oi_add_third_party_library(oi_monocypher
  SOURCES ${oi_monocypher_source}
  INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/third_party/monocypher/src
  DEFINITIONS MONOCYPHER_CPP_NAMESPACE=oi_monocypher)

# 运行记录库，按 C 编译，禁用加载扩展和双引号字符串。
oi_add_third_party_library(oi_sqlite
  SOURCES ${PROJECT_SOURCE_DIR}/third_party/sqlite/sqlite3.c
  INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/third_party/sqlite
  LIBS Threads::Threads
  DEFINITIONS SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0)

# OPC UA 服务器，按 C 编译（third_party/open62541/NOTICE.md）。静态链接，不从 DLL 导入。
set(oi_open62541_libs Threads::Threads)
if(WIN32)
  list(APPEND oi_open62541_libs ws2_32 iphlpapi bcrypt)
endif()
set(oi_open62541_definitions "")
if(APPLE)
  # open62541.h 定义了 _XOPEN_SOURCE，macOS 的头文件因此藏起 ip_mreq 这类扩展；上游自己编译时也加这个宏。
  list(APPEND oi_open62541_definitions _DARWIN_C_SOURCE=1)
endif()
set(oi_open62541_source ${PROJECT_SOURCE_DIR}/third_party/open62541/open62541.c)
if(TARGET oi::openssl)
  # 合并成单个文件的源码里带着 OpenSSL 的加密插件，用这个宏打开，不用另外生成。
  set(oi_open62541_source open62541_openssl.c)
  list(APPEND oi_open62541_libs oi::openssl)
  list(APPEND oi_open62541_definitions UA_ENABLE_ENCRYPTION_OPENSSL)
endif()
oi_add_third_party_library(oi_open62541
  SOURCES ${oi_open62541_source}
  INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/third_party/open62541
  LIBS ${oi_open62541_libs}
  DEFINITIONS ${oi_open62541_definitions})
if(NOT MSVC)
  # 它的平衡树按不同的指针类型读写同一处，GCC -O3 会因此优化错：定时的函数不再被叫到，结果送不出去。
  target_compile_options(oi_open62541 PRIVATE -fno-strict-aliasing)
endif()

# 除 main.cpp 以外都编成静态库，测试（tests/oi_station）直接调用，或在进程内起服务。
add_library(oi_station_server STATIC
  acceleration.cpp
  acceleration_check.cpp
  account_cli.cpp
  annotation_assistant.cpp
  api_json.cpp
  audit_log.cpp
  auth.cpp
  base64.cpp
  camera_tuner.cpp
  config_files.cpp
  console_input.cpp
  dataset_store.cpp
  entry_name.cpp
  event_hub.cpp
  file_write.cpp
  flow_try.cpp
  font_library.cpp
  http_rules.cpp
  image_decode.cpp
  image_file.cpp
  image_message.cpp
  integration.cpp
  integration_config.cpp
  label_document.cpp
  label_store.cpp
  label_suggestions.cpp
  local_host_names.cpp
  lock_manager.cpp
  log_tail.cpp
  mes_client.cpp
  mes_sender.cpp
  model_library.cpp
  named_dirs.cpp
  opcua_security.cpp
  opcua_server.cpp
  output_input.cpp
  output_json.cpp
  part_ids.cpp
  password_hash.cpp
  plc_link.cpp
  python_scripts.cpp
  recorder.cpp
  result_compare.cpp
  run_manager.cpp
  sample_store.cpp
  secure_random.cpp
  secure_web.cpp
  self_check.cpp
  sha256.cpp
  station_log.cpp
  station_server.cpp
  time_text.cpp
  tls_certificate.cpp
  tls_client.cpp
  training_jobs.cpp
  training_requests.cpp
  training_service.cpp
  training_setup.cpp
  training_weights.cpp
  upload_store.cpp
  users_file.cpp
  utf8_text.cpp
  windows_service.cpp
  zip_file.cpp)
# plugins/common 里只有头文件的约定（oi/tensorrt_control.h、oi/select_backend.h）和 Modbus TCP 客户端。
if(NOT TARGET oi::modbus_tcp)  # OI_BUILD_PLUGINS=OFF
  add_subdirectory(${PROJECT_SOURCE_DIR}/plugins/common ${PROJECT_BINARY_DIR}/plugins/common)
endif()
target_include_directories(oi_station_server PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/plugins/common/include)
# 工位的运行和存图用 oi_cli live 的 LiveRunner、LiveImageSaver，样图的 PGM、PPM 用 oi_cli 读
# PGM、PPM 的代码（都在 apps/oi_cli）。
target_link_libraries(oi_station_server
  PUBLIC oi::core oi::modbus_tcp oi_cli_live oi_python_host oi_station_third_party oi_monocypher
         oi_sqlite
  PRIVATE oi_cli_netpbm oi_open62541 oi::ocr_font_file)
target_compile_definitions(oi_station_server PUBLIC OI_STATION_VERSION="${PROJECT_VERSION}")
if(WIN32)
  # 系统随机数 BCryptGenRandom（secure_random.cpp）、Windows 服务管理器（windows_service.cpp）、
  # 列出网卡地址 GetAdaptersAddresses（local_host_names.cpp）、检查 MES 的证书（tls_client.cpp）。
  target_link_libraries(oi_station_server PRIVATE bcrypt advapi32 crypt32 iphlpapi)
endif()
if(TARGET oi::cv_imgio)
  # 带 OpenCV 编译时能存图（image_file.cpp），同 oi_cli live；样图认 PNG、JPEG、BMP（image_decode.cpp）。
  target_link_libraries(oi_station_server PRIVATE oi::cv_imgio)
  target_compile_definitions(oi_station_server PRIVATE OI_STATION_WITH_OPENCV=1)
endif()

add_executable(oi_station main.cpp)
target_link_libraries(oi_station PRIVATE oi_station_server)
if(WIN32)
  # 让命令行参数按 UTF-8 传进来（中文路径），同 oi_cli.manifest。
  target_sources(oi_station PRIVATE oi_station.manifest)
endif()
