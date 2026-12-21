# Receiver SDKs never become dependencies of the processor executable. These
# private modules ship together, and are loaded only for the selected receiver.
set(BLAH2_RECEIVER_ABI_INPUT "${CMAKE_CXX_COMPILER_ID}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_SIZEOF_VOID_P}|${CMAKE_CXX_FLAGS}")
foreach(interface src/capture/ReceiverModule.h src/capture/Source.h
    src/capture/Recording.h src/capture/RecordingAcquisition.h
    src/capture/PairedCpiQueue.h src/capture/PairedCpiSource.h
    src/capture/kraken/HeimdallFrame.h src/data/IqData.h
    src/data/FloatCaptureBlocks.h src/data/IqSampleView.h)
  file(SHA256 "${PROJECT_ROOT}/${interface}" interface_hash)
  string(APPEND BLAH2_RECEIVER_ABI_INPUT "|${interface_hash}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_ROOT}/${interface}")
endforeach()
string(SHA256 BLAH2_RECEIVER_COHORT "${BLAH2_RECEIVER_ABI_INPUT}")
set(BLAH2_NETWORKIQ_SOURCES "")
if(BLAH2_ENABLE_NETWORKIQ)
  set(BLAH2_NETWORKIQ_SOURCES src/capture/NetworkIQ.cpp src/capture/NetworkFrame.h)
endif()
set(BLAH2_RECEIVER_CODE_INPUT "")
foreach(source src/capture/Source.cpp src/capture/Source.h src/capture/Recording.cpp
    src/capture/Capture.cpp src/capture/Capture.h
    src/capture/PortableClipRecorder.cpp src/capture/PortableClipRecorder.h
    src/capture/RecordingAcquisition.h src/capture/RecordingAcquisitionJson.h
    src/capture/RecordingContextConfig.h
    src/capture/kraken/KrakenClipRecorder.cpp src/capture/kraken/KrakenClipRecorder.h
    src/capture/kraken/HeimdallFrame.cpp src/capture/kraken/HeimdallFrame.h
    src/capture/IqClip.h src/capture/Sha256.h
    src/capture/kraken/Kraken.cpp src/capture/rspduo/RspDuo.cpp
    src/capture/usrp/Usrp.cpp src/capture/hackrf/HackRf.cpp
    ${BLAH2_NETWORKIQ_SOURCES}
    src/capture/cr8/Cr8Api.h src/capture/cr8/Cr8.h
    src/capture/cr8/Cr8.cpp src/capture/cr8/Cr8NativeDriver.cpp)
  file(SHA256 "${PROJECT_ROOT}/${source}" source_hash)
  string(APPEND BLAH2_RECEIVER_CODE_INPUT "|${source_hash}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_ROOT}/${source}")
endforeach()
string(SHA256 BLAH2_RECEIVER_CODE_FINGERPRINT "${BLAH2_RECEIVER_CODE_INPUT}")
set(BLAH2_BUILT_USRP ${BLAH2_ENABLE_USRP})
set(BLAH2_BUILT_HACKRF ${BLAH2_ENABLE_HACKRF})
set(BLAH2_BUILT_RSPDUO ${BLAH2_ENABLE_RSPDUO})
set(BLAH2_BUILT_CR8 OFF)
if(BLAH2_ENABLE_CR8 AND DLCR_INCLUDE_DIR AND DLCR_LIBRARY)
  set(BLAH2_BUILT_CR8 ON)
endif()
include(${PROJECT_ROOT}/cmake/RspduoLocalKit.cmake)
configure_file("${PROJECT_ROOT}/cmake/ReceiverCohort.h.in"
  "${PROJECT_BINARY_DIR}/receiver-generated/ReceiverCohort.h" @ONLY)
if(BLAH2_LOCAL_BUILD_RSPDUO)
  blah2_write_rspduo_plan()
endif()

add_library(blah2CaptureCore SHARED
  ${PROJECT_ROOT}/src/capture/Source.cpp
  ${PROJECT_ROOT}/src/capture/Recording.cpp
  ${PROJECT_ROOT}/src/capture/PortableClipRecorder.cpp
  ${PROJECT_ROOT}/src/capture/kraken/HeimdallFrame.cpp
  ${PROJECT_ROOT}/src/data/IqData.cpp)
target_compile_features(blah2CaptureCore PUBLIC cxx_std_17)
target_include_directories(blah2CaptureCore PRIVATE "${PROJECT_BINARY_DIR}/receiver-generated")
target_link_libraries(blah2CaptureCore PRIVATE blah2RapidJson Threads::Threads)
set_target_properties(blah2CaptureCore PROPERTIES OUTPUT_NAME blah2-capture-core
  VERSION 1.0.0 SOVERSION 1 LIBRARY_OUTPUT_DIRECTORY "${BLAH2_OUTPUT_DIR}"
  BUILD_WITH_INSTALL_RPATH TRUE
  BUILD_RPATH "${BLAH2_RUNTIME_RPATH}" INSTALL_RPATH "${BLAH2_RUNTIME_RPATH}")

add_library(blah2ReceiverLoader STATIC ${PROJECT_ROOT}/src/capture/ReceiverLoader.cpp)
target_compile_features(blah2ReceiverLoader PUBLIC cxx_std_17)
target_include_directories(blah2ReceiverLoader PRIVATE "${PROJECT_BINARY_DIR}/receiver-generated")
target_link_libraries(blah2ReceiverLoader PUBLIC blah2CaptureCore PRIVATE blah2RapidJson ${CMAKE_DL_LIBS})

function(blah2_add_receiver target name definition source)
  add_library(${target} MODULE ${PROJECT_ROOT}/src/capture/ReceiverFactory.cpp ${source})
  target_compile_features(${target} PRIVATE cxx_std_17)
  target_compile_definitions(${target} PRIVATE ${definition}=1)
  target_include_directories(${target} PRIVATE "${PROJECT_BINARY_DIR}/receiver-generated")
  target_link_libraries(${target} PRIVATE blah2CaptureCore Threads::Threads ${ARGN})
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(${target} PRIVATE "-Wl,-z,defs")
  endif()
  set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME "blah2-receiver-${name}"
    LIBRARY_OUTPUT_DIRECTORY "${BLAH2_OUTPUT_DIR}"
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES
    BUILD_WITH_INSTALL_RPATH TRUE
    BUILD_RPATH "${BLAH2_RUNTIME_RPATH}" INSTALL_RPATH "${BLAH2_RUNTIME_RPATH}")
  if(APPLE)
    set_target_properties(${target} PROPERTIES SUFFIX ".dylib")
  endif()
endfunction()
if(BLAH2_ENABLE_NETWORKIQ)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(NETWORKIQ_ZMQ REQUIRED IMPORTED_TARGET libzmq>=4.3)
  blah2_add_receiver(blah2ReceiverNetworkIQ networkiq BLAH2_MODULE_NETWORKIQ
    ${PROJECT_ROOT}/src/capture/NetworkIQ.cpp PkgConfig::NETWORKIQ_ZMQ)
endif()
if(BLAH2_ENABLE_USRP)
  blah2_add_receiver(blah2ReceiverUsrp usrp BLAH2_MODULE_USRP
    ${PROJECT_ROOT}/src/capture/usrp/Usrp.cpp ${UHD_LIBRARIES})
  target_include_directories(blah2ReceiverUsrp PRIVATE ${UHD_INCLUDE_DIRS})
  target_link_libraries(blah2ReceiverUsrp PRIVATE blah2RapidJson)
endif()
if(BLAH2_ENABLE_HACKRF)
  if(APPLE)
    blah2_add_receiver(blah2ReceiverHackrf hackrf BLAH2_MODULE_HACKRF
      ${PROJECT_ROOT}/src/capture/hackrf/HackRf.cpp ${HACKRF_LIBRARY})
  else()
    blah2_add_receiver(blah2ReceiverHackrf hackrf BLAH2_MODULE_HACKRF
      ${PROJECT_ROOT}/src/capture/hackrf/HackRf.cpp PkgConfig::HACKRF)
  endif()
  target_include_directories(blah2ReceiverHackrf PRIVATE ${HACKRF_INCLUDE_DIRS})
  target_link_libraries(blah2ReceiverHackrf PRIVATE blah2RapidJson)
endif()
if(BLAH2_ENABLE_RSPDUO)
  blah2_add_receiver(blah2ReceiverRspduo rspduo BLAH2_MODULE_RSPDUO
    ${PROJECT_ROOT}/src/capture/rspduo/RspDuo.cpp blah2Sdrplay)
  if(APPLE)
    # The official macOS SDK uses @rpath/libsdrplay_api.so.3 and its installer
    # places the runtime symlinks in /usr/local/lib on both Mac architectures.
    # Keep this lookup scoped to RSPduo; never retain a private extraction path
    # or copy the licensed runtime into the artifact.
    set_property(TARGET blah2ReceiverRspduo APPEND PROPERTY INSTALL_RPATH "/usr/local/lib")
  endif()
  # Linux vendor-local lookup remains scoped to the RSPduo loader.
endif()
if(BLAH2_ENABLE_CR8 OR BUILD_TESTING)
  add_library(blah2Cr8Adapter STATIC
    ${PROJECT_ROOT}/src/capture/cr8/Cr8.cpp
    ${PROJECT_ROOT}/src/capture/cr8/Cr8NativeDriver.cpp)
  target_compile_features(blah2Cr8Adapter PUBLIC cxx_std_17)
  set_target_properties(blah2Cr8Adapter PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(blah2Cr8Adapter PUBLIC blah2CaptureCore PRIVATE blah2RapidJson Threads::Threads)
  if(DLCR_INCLUDE_DIR)
    target_include_directories(blah2Cr8Adapter SYSTEM PUBLIC "${DLCR_INCLUDE_DIR}")
    target_compile_definitions(blah2Cr8Adapter PUBLIC BLAH2_HAVE_DLCR_HEADER=1)
    # Compile-verify every real <dlcr.h> C symbol signature even on header-only hosts.
    add_library(blah2Cr8NativeHeaderVerify OBJECT
      ${PROJECT_ROOT}/src/capture/cr8/Cr8NativeDriver.cpp)
    target_compile_features(blah2Cr8NativeHeaderVerify PRIVATE cxx_std_17)
    target_include_directories(blah2Cr8NativeHeaderVerify PRIVATE "${PROJECT_ROOT}/src")
    target_include_directories(blah2Cr8NativeHeaderVerify SYSTEM PRIVATE "${DLCR_INCLUDE_DIR}")
    target_compile_definitions(blah2Cr8NativeHeaderVerify PRIVATE
      BLAH2_HAVE_DLCR_HEADER=1 BLAH2_HAVE_LIBDLCR_LIBRARY=1)
  endif()
  if(BLAH2_BUILT_CR8)
    target_compile_definitions(blah2Cr8Adapter PRIVATE BLAH2_HAVE_LIBDLCR_LIBRARY=1)
    target_link_libraries(blah2Cr8Adapter PRIVATE "${DLCR_LIBRARY}")
  endif()
endif()
if(BLAH2_BUILT_CR8)
  blah2_add_receiver(blah2ReceiverCr8 cr8 BLAH2_MODULE_CR8
    ${PROJECT_ROOT}/src/capture/cr8/Cr8.cpp "${DLCR_LIBRARY}")
  target_sources(blah2ReceiverCr8 PRIVATE ${PROJECT_ROOT}/src/capture/cr8/Cr8NativeDriver.cpp)
  target_include_directories(blah2ReceiverCr8 SYSTEM PRIVATE "${DLCR_INCLUDE_DIR}")
  target_compile_definitions(blah2ReceiverCr8 PRIVATE
    BLAH2_HAVE_DLCR_HEADER=1 BLAH2_HAVE_LIBDLCR_LIBRARY=1)
  target_link_libraries(blah2ReceiverCr8 PRIVATE blah2RapidJson)
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(${PROJECT_ROOT}/cmake/ReceiverModuleTests.cmake)
endif()
