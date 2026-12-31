cmake_minimum_required(VERSION 3.16)
if(COMMAND cmake_policy)
  cmake_policy(SET CMP0003 NEW)
  cmake_policy(SET CMP0068 NEW)
endif(COMMAND cmake_policy)

project(blah2)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CMakePrintHelpers)
include(CTest)

if(APPLE)
  # Mach-O resolves adjacent private libraries relative to the loading binary.
  set(BLAH2_RUNTIME_RPATH "@loader_path")
else()
  set(BLAH2_RUNTIME_RPATH "$ORIGIN")
endif()

option(BLAH2_KRAKEN_ONLY "Build only the Kraken capture backend" OFF)
option(BLAH2_BUILD_OFFLINE_TOOLS "Build replay-only analysis executables" OFF)
option(BLAH2_BUILD_BENCHMARKS "Build opt-in performance benchmark executables" OFF)
# Keep the historical CMake behavior unless a caller explicitly selects the
# individual live backends. Kraken remains the always-available baseline.
set(BLAH2_OPTIONAL_RECEIVER_DEFAULT ON)
if(BLAH2_KRAKEN_ONLY)
  set(BLAH2_OPTIONAL_RECEIVER_DEFAULT OFF)
endif()
option(BLAH2_ENABLE_RSPDUO "Build the SDRplay RSPduo live capture backend"
  ${BLAH2_OPTIONAL_RECEIVER_DEFAULT})
option(BLAH2_LOCAL_BUILD_RSPDUO "Ship our RSPduo source kit for local compilation against a user-installed SDK" OFF)
if(BLAH2_LOCAL_BUILD_RSPDUO AND BLAH2_ENABLE_RSPDUO)
  message(FATAL_ERROR "Select either a precompiled RSPduo adapter or its local build kit")
endif()
option(BLAH2_ENABLE_USRP "Build the Ettus USRP live capture backend"
  ${BLAH2_OPTIONAL_RECEIVER_DEFAULT})
option(BLAH2_ENABLE_HACKRF "Build the HackRF live capture backend"
  ${BLAH2_OPTIONAL_RECEIVER_DEFAULT})
option(BLAH2_ENABLE_NETWORKIQ "Build the optional ZeroMQ Network IQ adapter and sender" OFF)
option(BLAH2_ENABLE_CR8 "Build the experimental Dragon Labs CR-8 (libdlcr) capture backend" OFF)
set(BLAH2_CR8_INCLUDE_DIR "" CACHE PATH "Optional directory containing Dragon Labs dlcr.h")
set(BLAH2_CR8_LIBRARY_DIR "" CACHE PATH "Optional directory containing libdlcr")

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Werror -ffp-contract=off")
set(BLAH2_SANITIZE "" CACHE STRING
  "Optional sanitizer suite (e.g. 'address,undefined' or 'thread'); empty in Release")
if(BLAH2_SANITIZE)
  message(STATUS "Enabling sanitizers: ${BLAH2_SANITIZE}")
  add_compile_options(-fsanitize=${BLAH2_SANITIZE} -fno-omit-frame-pointer -fno-optimize-sibling-calls)
  add_link_options(-fsanitize=${BLAH2_SANITIZE})
elseif(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND
    (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
  add_compile_options(-fstack-protector-strong)
endif()
# GCC 15 diagnoses RapidJSON 1.1's intentionally unusable StringRef assignment
# body while parsing the vendor header, even though that template is never
# instantiated. Keep all project warnings fatal and isolate only this new
# vendor-header diagnostic until RapidJSON ships the upstream correction.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
    CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-error=template-body")
endif()

find_package(Threads REQUIRED)
find_package(asio QUIET)
if(NOT TARGET asio::asio)
  find_path(ASIO_INCLUDE_DIR asio.hpp REQUIRED)
  add_library(asio_system INTERFACE)
  target_include_directories(asio_system INTERFACE ${ASIO_INCLUDE_DIR})
  target_compile_definitions(asio_system INTERFACE ASIO_STANDALONE)
  add_library(asio::asio ALIAS asio_system)
endif()
include(cmake/RapidJson.cmake)
find_package(ryml CONFIG REQUIRED)
# rapidyaml 0.16 keeps the legacy extraction operators behind this explicit
# compatibility switch. The processor will migrate to .load() separately.
add_compile_definitions(RYML_WITH_LEGACY_OPERATORS)
find_package(httplib CONFIG REQUIRED)
find_package(Armadillo REQUIRED)
find_library(BLAH2_FFTW3_LIBRARY NAMES fftw3 REQUIRED)
find_library(BLAH2_FFTW3_THREADS_LIBRARY NAMES fftw3_threads REQUIRED)
find_path(BLAH2_FFTW3_INCLUDE_DIR NAMES fftw3.h REQUIRED)
if(BUILD_TESTING)
  find_package(Catch2 3 CONFIG REQUIRED)
endif()

if(BLAH2_ENABLE_USRP)
  set(CMAKE_PREFIX_PATH "/opt/uhd" ${CMAKE_PREFIX_PATH})
  # Current capture/setter/getter API is compile-qualified against Ubuntu 22.04
  # UHD 4.1.0.5 as well as Fedora's UHD 4.9; no private newer UHD is required.
  find_package(UHD "4.1.0.0" CONFIG REQUIRED)
endif()

if(BLAH2_ENABLE_HACKRF)
  if(APPLE)
    # Homebrew's libhackrf.pc can retain a replaced libusb Cellar path.
    find_path(HACKRF_INCLUDE_DIR libhackrf/hackrf.h REQUIRED)
    find_library(HACKRF_LIBRARY NAMES hackrf REQUIRED)
    set(HACKRF_INCLUDE_DIRS "${HACKRF_INCLUDE_DIR}")
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(HACKRF REQUIRED IMPORTED_TARGET libhackrf)
  endif()
endif()

if(BLAH2_ENABLE_CR8 OR BLAH2_CR8_INCLUDE_DIR)
  find_path(DLCR_INCLUDE_DIR NAMES dlcr.h
    HINTS ${BLAH2_CR8_INCLUDE_DIR}
    NO_DEFAULT_PATH)
  if(NOT DLCR_INCLUDE_DIR)
    find_path(DLCR_INCLUDE_DIR NAMES dlcr.h)
  endif()
  find_library(DLCR_LIBRARY NAMES dlcr
    HINTS ${BLAH2_CR8_LIBRARY_DIR}
    NO_DEFAULT_PATH)
  if(NOT DLCR_LIBRARY)
    find_library(DLCR_LIBRARY NAMES dlcr)
  endif()
  if(BLAH2_ENABLE_CR8 AND NOT DLCR_INCLUDE_DIR)
    message(FATAL_ERROR
      "BLAH2_ENABLE_CR8=ON requires dlcr.h (set -DBLAH2_CR8_INCLUDE_DIR=/path/to/dlcr_headers)")
  endif()
  if(DLCR_INCLUDE_DIR)
    message(STATUS "Dragon Labs CR-8 header: ${DLCR_INCLUDE_DIR}/dlcr.h")
  endif()
  if(DLCR_LIBRARY)
    message(STATUS "Dragon Labs CR-8 runtime library: ${DLCR_LIBRARY}")
  elseif(BLAH2_ENABLE_CR8)
    message(STATUS "Dragon Labs CR-8: header-only adapter build (libdlcr library not found; runtime module disabled)")
  endif()
endif()

set(PROJECT_ROOT "${PROJECT_SOURCE_DIR}")
set(BLAH2_OUTPUT_DIR "${PROJECT_ROOT}/bin" CACHE PATH "Executable and GPU module directory")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${BLAH2_OUTPUT_DIR}")
file(MAKE_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
set(PROJECT_BINARY_TEST_DIR "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/test")
set(PROJECT_BINARY_TEST_UNIT_DIR "${PROJECT_BINARY_TEST_DIR}/unit")
set(PROJECT_BINARY_TEST_FUNCTIONAL_DIR "${PROJECT_BINARY_TEST_DIR}/functional")
set(PROJECT_BINARY_TEST_COMPARISON_DIR "${PROJECT_BINARY_TEST_DIR}/comparison")

message("Binary path: ${PROJECT_BINARY_DIR}")
message("Binary test path: ${PROJECT_BINARY_TEST_DIR}")

# include from top-level src dir
include_directories(src)

# TODO: create FindSdrplay.cmake for this
if(BLAH2_ENABLE_RSPDUO)
  # The official macOS API 3.15 installer supplies a universal Mach-O
  # library with this Unix-compatible filename (not a .dylib filename).
  set(BLAH2_SDRPLAY_LIBRARY_DEFAULT "/usr/local/lib/libsdrplay_api.so.3.15")
  set(BLAH2_SDRPLAY_INCLUDE_DIR "/usr/local/include" CACHE PATH
    "Directory containing sdrplay_api.h")
  set(BLAH2_SDRPLAY_LIBRARY "${BLAH2_SDRPLAY_LIBRARY_DEFAULT}" CACHE FILEPATH
    "SDRplay API 3.15 shared library")
  if(NOT EXISTS "${BLAH2_SDRPLAY_INCLUDE_DIR}/sdrplay_api.h")
    message(FATAL_ERROR "SDRplay header not found: ${BLAH2_SDRPLAY_INCLUDE_DIR}/sdrplay_api.h")
  endif()
  if(NOT EXISTS "${BLAH2_SDRPLAY_LIBRARY}")
    message(FATAL_ERROR "SDRplay library not found: ${BLAH2_SDRPLAY_LIBRARY}")
  endif()
  add_library(blah2Sdrplay UNKNOWN IMPORTED)
  set_target_properties(blah2Sdrplay PROPERTIES
    IMPORTED_LOCATION "${BLAH2_SDRPLAY_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${BLAH2_SDRPLAY_INCLUDE_DIR}")
endif()

include(cmake/ReceiverModules.cmake)

include(cmake/ProcessingLibraries.cmake)

if(BLAH2_BUILD_BENCHMARKS)
  add_executable(benchmarkMultiIlluminatorCpu
    test/benchmark/MultiIlluminatorCpuBenchmark.cpp)
  target_link_libraries(benchmarkMultiIlluminatorCpu PRIVATE
    blah2MultiIlluminatorRadar blah2Channelizer)
  add_executable(benchmarkWidebandCpuChannelizer
    test/benchmark/WidebandCpuChannelizerBenchmark.cpp)
  target_include_directories(benchmarkWidebandCpuChannelizer SYSTEM PRIVATE
    ${BLAH2_FFTW3_INCLUDE_DIR})
  target_link_libraries(benchmarkWidebandCpuChannelizer PRIVATE
    blah2Channelizer ${BLAH2_FFTW3_LIBRARY} ${BLAH2_FFTW3_THREADS_LIBRARY}
    Threads::Threads)
endif()

# TODO: Move to separate src/CMakeLists.txt
set(BLAH2_CAPTURE_SOURCES
  src/capture/Capture.cpp
  src/capture/Replay.cpp
  src/capture/kraken/Kraken.cpp
  src/capture/kraken/KrakenClipRecorder.cpp)
if(BLAH2_ENABLE_NETWORKIQ)
  add_executable(blah2-iq-send src/capture/NetworkSender.cpp ${BLAH2_CAPTURE_SOURCES})
  target_link_libraries(blah2-iq-send PRIVATE blah2ReceiverLoader blah2RapidJson
    ryml::ryml httplib::httplib PkgConfig::NETWORKIQ_ZMQ Threads::Threads)
  set_target_properties(blah2-iq-send PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "${BLAH2_RUNTIME_RPATH}")
  if(BUILD_TESTING)
    add_executable(testNetworkIQ test/unit/capture/TestNetworkIQ.cpp)
    target_link_libraries(testNetworkIQ PRIVATE blah2ReceiverLoader PkgConfig::NETWORKIQ_ZMQ Threads::Threads)
    add_dependencies(testNetworkIQ blah2ReceiverNetworkIQ)
    add_test(NAME networkIQ COMMAND testNetworkIQ)
    set_tests_properties(networkIQ PROPERTIES TIMEOUT 60)
  endif()
  if(TARGET blah2ReceiverUsrp)
    add_dependencies(blah2-iq-send blah2ReceiverUsrp)
  endif()
endif()
add_executable(blah2 src/blah2.cpp ${BLAH2_CAPTURE_SOURCES}
  src/process/analysis/ComplexCutoutRecorder.cpp
  src/process/analysis/ReplayEchoInjector.cpp
  src/process/integration/DirectPathCoherentReplay.cpp
  src/process/utility/Socket.cpp
  src/data/meta/Timing.cpp
)

if(BUILD_TESTING OR BLAH2_BUILD_OFFLINE_TOOLS)
  include(cmake/ResidentReplayInspector.cmake)
  include(cmake/DirectPathCoherentReplay.cmake)
  # Replay-only production beam/CFAR evidence emitter. It is never linked into
  # the live processor and has no configuration default or deployment hook.
  add_executable(detectionManifoldGridReplay
    src/process/analysis/DetectionManifoldGridReplay.cpp)
  target_link_libraries(detectionManifoldGridReplay PRIVATE blah2Fusion)
  if(NOT BLAH2_BUILD_OFFLINE_TOOLS)
    set_target_properties(detectionManifoldGridReplay PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  endif()
endif()

target_link_libraries(blah2 PRIVATE 
  blah2Channelizer
  blah2MultiIlluminatorRadar
  asio::asio
  ryml::ryml
  httplib::httplib
  ${CMAKE_DL_LIBS}
  blah2ReceiverLoader
)
set_target_properties(blah2 PROPERTIES BUILD_RPATH "${BLAH2_RUNTIME_RPATH}" INSTALL_RPATH "${BLAH2_RUNTIME_RPATH}"
  BUILD_WITH_INSTALL_RPATH TRUE)
foreach(receiver blah2ReceiverUsrp blah2ReceiverHackrf blah2ReceiverRspduo blah2ReceiverCr8 blah2ReceiverNetworkIQ)
  if(TARGET ${receiver})
    add_dependencies(blah2 ${receiver})
  endif()
endforeach()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 13)
  # GCC 13+ can misdiagnose cpp-httplib's inlined std::regex bookkeeping.
  # Keep this external-header warning visible without making it fatal.
  target_compile_options(blah2 PRIVATE -Wno-error=array-bounds)
endif()

if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  # Pure C++ provenance checks: no receiver, DSP library or GPU runtime needed.
  add_executable(testCanonicalIqLineage test/unit/data/TestCanonicalIqLineage.cpp)
  target_include_directories(testCanonicalIqLineage PRIVATE ${PROJECT_SOURCE_DIR}/src)
  set_target_properties(testCanonicalIqLineage PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME canonicalIqLineageContract COMMAND testCanonicalIqLineage)
  add_executable(testFrontendPlan test/unit/process/conditioning/TestFrontendPlan.cpp)
  target_link_libraries(testFrontendPlan PRIVATE blah2FrontendPlan)
  # Native/package builds must remain testable without an npm dependency tree.
  # The exact-source CI and macOS acceptance lanes install API dependencies and
  # additionally compare these native frames against the canonical API plan.
  add_test(NAME frontendPlanNativeContract COMMAND testFrontendPlan)
  set_tests_properties(frontendPlanNativeContract PROPERTIES TIMEOUT 10)
  if(EXISTS "${PROJECT_SOURCE_DIR}/api/node_modules/js-yaml/index.js")
    add_test(NAME frontendPlanParity COMMAND ${CMAKE_COMMAND} -E env
      VECTORWARP_FRONTEND_PLAN_TEST=$<TARGET_FILE:testFrontendPlan>
      node --test ${PROJECT_SOURCE_DIR}/api/frontend-plan.test.js)
    set_tests_properties(frontendPlanParity PROPERTIES TIMEOUT 15)
  endif()
  set_tests_properties(canonicalIqLineageContract PROPERTIES TIMEOUT 10)
  add_executable(testProductionRawIq
    test/unit/process/analysis/TestProductionRawIq.cpp)
  target_link_libraries(testProductionRawIq PRIVATE
    blah2MultiIlluminatorRadar Catch2::Catch2WithMain)
  set_target_properties(testProductionRawIq PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME productionRawIqParity COMMAND testProductionRawIq)
  set_tests_properties(productionRawIqParity PROPERTIES TIMEOUT 60
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_test(NAME referenceClutterPerformance COMMAND testProductionRawIq "[reference-clutter-performance]")
  set_tests_properties(referenceClutterPerformance PROPERTIES TIMEOUT 30 LABELS "performance"
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_test(NAME clutterWorkersPerformance COMMAND testProductionRawIq "[clutter-workers-performance]")
  set_tests_properties(clutterWorkersPerformance PROPERTIES TIMEOUT 30 LABELS "performance"
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_executable(testSubbandChannelizer
    test/unit/process/conditioning/TestSubbandChannelizer.cpp
    test/unit/process/conditioning/TestIlluminatorChannelizerBank.cpp)
  target_link_libraries(testSubbandChannelizer PRIVATE
    blah2Channelizer Catch2::Catch2WithMain)
  set_target_properties(testSubbandChannelizer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME subbandChannelizer COMMAND testSubbandChannelizer)
  add_executable(testFixedExecutor
    test/unit/process/utility/TestFixedExecutor.cpp)
  target_link_libraries(testFixedExecutor PRIVATE
    blah2FixedExecutor Catch2::Catch2WithMain)
  set_target_properties(testFixedExecutor PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME fixedExecutor COMMAND testFixedExecutor)
  add_executable(testGpuWidebandChannelizer
    test/unit/process/ambiguity/TestGpuWidebandChannelizer.cpp
    src/process/ambiguity/GpuWidebandChannelizer.cpp)
  target_link_libraries(testGpuWidebandChannelizer PRIVATE
    blah2Channelizer Catch2::Catch2WithMain ${BLAH2_FFTW3_LIBRARY})
  set_target_properties(testGpuWidebandChannelizer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME gpuWidebandChannelizerContract
    COMMAND testGpuWidebandChannelizer)
  add_executable(mockGpuWidebandWorker
      test/unit/process/ambiguity/MockGpuWidebandWorker.cpp)
    target_link_libraries(mockGpuWidebandWorker PRIVATE
      blah2GpuWidebandProcess)
    add_executable(testGpuWidebandProcess
      test/unit/process/ambiguity/TestGpuWidebandProcess.cpp)
    add_dependencies(testGpuWidebandProcess mockGpuWidebandWorker)
    target_compile_definitions(testGpuWidebandProcess PRIVATE
      GPU_WIDEBAND_MOCK="$<TARGET_FILE:mockGpuWidebandWorker>")
    target_link_libraries(testGpuWidebandProcess PRIVATE
      blah2GpuWidebandProcess Catch2::Catch2WithMain)
    add_test(NAME gpuWidebandWorkerProtocol COMMAND testGpuWidebandProcess)
  set_tests_properties(gpuWidebandWorkerProtocol PROPERTIES TIMEOUT 10)
  add_executable(testMultiIlluminatorRadar
    test/unit/process/analysis/TestMultiIlluminatorRadar.cpp
    test/unit/process/analysis/TestTemporalEvidence.cpp
    test/unit/process/analysis/TestDirectPathCoherentExperiment.cpp
    src/capture/Replay.cpp
    src/data/meta/Timing.cpp)
  target_link_libraries(testMultiIlluminatorRadar PRIVATE
    blah2MultiIlluminatorRadar blah2Channelizer blah2DirectPathCoherentReplay Catch2::Catch2WithMain)
  set_target_properties(testMultiIlluminatorRadar PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME multiIlluminatorRadar COMMAND testMultiIlluminatorRadar)
  set_tests_properties(multiIlluminatorRadar PROPERTIES TIMEOUT 60
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_test(NAME canonicalInputTimingPerformance COMMAND testMultiIlluminatorRadar "[input-timing-performance]")
  set_tests_properties(canonicalInputTimingPerformance PROPERTIES TIMEOUT 10 LABELS "performance")
  add_test(NAME temporalCfarPassPerformance COMMAND testMultiIlluminatorRadar "[temporal-cfar-performance]")
  set_tests_properties(temporalCfarPassPerformance PROPERTIES TIMEOUT 60 LABELS "performance")
  add_test(NAME canonicalDyadicObservation COMMAND testMultiIlluminatorRadar "[dyadic-live]")
  set_tests_properties(canonicalDyadicObservation PROPERTIES TIMEOUT 20
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_executable(testResidentTransportOpt
    test/unit/process/ambiguity/TestResidentTransportOpt.cpp)
  target_link_libraries(testResidentTransportOpt PRIVATE
    blah2MultiIlluminatorRadar blah2GpuWidebandProcess Catch2::Catch2WithMain)
  add_test(NAME residentTransportOpt COMMAND testResidentTransportOpt "[transport-wire]")
  set_tests_properties(residentTransportOpt PROPERTIES TIMEOUT 120
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  add_executable(testMultiChannelCoherentCombiner
    test/unit/process/integration/TestMultiChannelCoherentCombiner.cpp)
  target_link_libraries(testMultiChannelCoherentCombiner PRIVATE
    blah2MultiIlluminatorRadar Catch2::Catch2WithMain)
  set_target_properties(testMultiChannelCoherentCombiner PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
  add_test(NAME multiChannelCoherentCombiner COMMAND testMultiChannelCoherentCombiner)
  set_tests_properties(multiChannelCoherentCombiner PROPERTIES TIMEOUT 180
    ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
  # This regression deliberately uses JavaScript's canonical numeric JSON
  # serialization; substituting Python formatting would weaken its contract.
  find_program(BLAH2_TEST_NODE_EXECUTABLE NAMES node)
  if(NOT BLAH2_TEST_NODE_EXECUTABLE)
    message(FATAL_ERROR "BUILD_TESTING requires Node.js for detectionManifoldNativeGrid canonical JSON validation")
  endif()
  add_test(NAME detectionManifoldNativeGrid
    COMMAND ${Python3_EXECUTABLE}
      ${PROJECT_ROOT}/test/script/test_detection_manifold_native_grid.py
      --binary $<TARGET_FILE:detectionManifoldGridReplay>)
  include(cmake/RecordingTests.cmake)
endif()
if(BLAH2_KRAKEN_ONLY AND NOT BLAH2_ENABLE_RSPDUO AND
    NOT BLAH2_ENABLE_USRP AND NOT BLAH2_ENABLE_HACKRF AND NOT BLAH2_BUILT_CR8)
  target_compile_definitions(blah2 PRIVATE BLAH2_KRAKEN_ONLY=1)
endif()

include(cmake/GpuAcceleration.cmake)

option(BLAH2_QUALIFY_CAF_SOURCE_EVP "Enable an optional EVP backend for retained CAF source verification" OFF)
if(BLAH2_QUALIFY_CAF_SOURCE_EVP)
  find_package(OpenSSL QUIET COMPONENTS Crypto)
  if(TARGET OpenSSL::Crypto)
    add_library(blah2CafSourceEvp STATIC src/process/integration/CafSourceHash.cpp)
    set_target_properties(blah2CafSourceEvp PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_features(blah2CafSourceEvp PRIVATE cxx_std_17)
    target_include_directories(blah2CafSourceEvp PRIVATE "${PROJECT_ROOT}/src")
    target_compile_definitions(blah2CafSourceEvp PRIVATE VECTORWARP_CAF_SOURCE_OPENSSL=1)
    target_link_libraries(blah2CafSourceEvp PRIVATE OpenSSL::Crypto)
    foreach(consumer blah2 blah2GpuResidentVulkan)
      if(TARGET ${consumer})
        target_link_libraries(${consumer} PRIVATE blah2CafSourceEvp)
        target_compile_definitions(${consumer} PRIVATE VECTORWARP_BIND_CAF_SOURCE_EVP=1)
      endif()
    endforeach()
  endif()
endif()

# Native artifacts are one private ABI cohort. A runtime stage must include
# the capture-core SONAME and symlinks as well as every built adapter/module.
foreach(runtime_target blah2 blah2-iq-send blah2CaptureCore blah2GpuWorker blah2GpuVulkan
    blah2GpuWidebandVulkan blah2GpuResidentVulkan blah2ReceiverUsrp
    blah2ReceiverHackrf blah2ReceiverRspduo blah2ReceiverCr8 blah2ReceiverNetworkIQ)
  if(TARGET ${runtime_target})
    install(TARGETS ${runtime_target}
      RUNTIME DESTINATION bin COMPONENT NativeRuntime
      LIBRARY DESTINATION bin COMPONENT NativeRuntime)
  endif()
endforeach()

if(BUILD_TESTING)
add_executable(testAcceleration
  test/unit/process/ambiguity/TestAcceleration.cpp)
target_link_libraries(testAcceleration PRIVATE blah2Acceleration)
if(TARGET blah2GpuVulkan)
  add_dependencies(testAcceleration blah2GpuWorker)
endif()
add_executable(testAccelerationFallback
  test/unit/process/ambiguity/TestAccelerationFallback.cpp)
target_link_libraries(testAccelerationFallback PRIVATE blah2Acceleration)
add_test(NAME testAccelerationFallback COMMAND testAccelerationFallback)
add_test(NAME captureStartupPreparation COMMAND ${Python3_EXECUTABLE}
  ${PROJECT_ROOT}/test/script/test_capture_startup_preparation.py)
set_tests_properties(captureStartupPreparation PROPERTIES TIMEOUT 40)

add_executable(testClutterFft
  test/unit/process/clutter/TestClutterFft.cpp)
target_link_libraries(testClutterFft PRIVATE blah2RadarDsp)
add_test(NAME clutterFftPadding COMMAND testClutterFft)
set_tests_properties(clutterFftPadding PROPERTIES TIMEOUT 120)
add_executable(testWienerHopfLoading
  test/unit/process/clutter/TestWienerHopfLoading.cpp)
target_link_libraries(testWienerHopfLoading PRIVATE blah2RadarDsp blah2DirectPathCoherentReplay)
add_test(NAME wienerHopfRelativeDiagonalLoading COMMAND testWienerHopfLoading)

add_executable(testSlidingEca
  test/unit/process/clutter/TestSlidingEca.cpp)
target_link_libraries(testSlidingEca PRIVATE blah2MultiIlluminatorRadar)
add_test(NAME slidingEcaDirectPathCancellation COMMAND testSlidingEca)
set_tests_properties(wienerHopfRelativeDiagonalLoading PROPERTIES TIMEOUT 10)

# Compile the wrapper against a minimal FFTW 3.3.8-shaped header: the public
# API has a setter but no planner-thread getter.
add_executable(testFftwThreadsLegacy test/unit/process/utility/TestFftwThreadsLegacy.cpp)
target_compile_features(testFftwThreadsLegacy PRIVATE cxx_std_17)
target_include_directories(testFftwThreadsLegacy BEFORE PRIVATE
  ${PROJECT_ROOT}/test/unit/process/utility/legacy-fftw)
add_test(NAME fftwThreadStateLegacyApi COMMAND testFftwThreadsLegacy)

add_executable(testCfarEfficiency
  test/unit/process/detection/TestCfarEfficiency.cpp)
target_link_libraries(testCfarEfficiency PRIVATE blah2Detection)
add_test(NAME cfarExactOutput COMMAND testCfarEfficiency)
add_executable(testIqDataFifo
  test/unit/data/TestIqDataFifo.cpp)
target_link_libraries(testIqDataFifo PRIVATE blah2IqData blah2RapidJson Threads::Threads)
add_test(NAME iqDataFifo COMMAND testIqDataFifo)
# Exercise the real shared capture core, not a second IqData.cpp linked into
# the test. Relocating this binary with the native install tree also checks
# cross-DSO pool allocation/recycling and the runtime loader's library choice.
add_executable(testCapturePoolAbi test/unit/data/TestIqDataFifo.cpp)
target_link_libraries(testCapturePoolAbi PRIVATE blah2CaptureCore blah2RapidJson Threads::Threads)
set_target_properties(testCapturePoolAbi PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE
  INSTALL_RPATH "${BLAH2_RUNTIME_RPATH}")
add_test(NAME capturePoolSharedCoreAbi COMMAND testCapturePoolAbi)
include(cmake/JsonOutputTests.cmake)

# unit tests
if(APPLE)
  add_executable(testMacLocalReceiverGate test/macos/TestLocalReceiverGate.cpp)
  target_link_libraries(testMacLocalReceiverGate PRIVATE blah2RapidJson)
  add_test(NAME macLocalReceiverGate COMMAND testMacLocalReceiverGate)
  set_tests_properties(macLocalReceiverGate PROPERTIES TIMEOUT 15)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
  include(cmake/GpuProcessTests.cmake)
  if(TARGET testResidentTransportOpt AND TARGET blah2GpuWorker AND TARGET blah2GpuVulkan
      AND TARGET blah2GpuResidentVulkan AND TARGET blah2GpuWidebandVulkan)
    add_dependencies(testResidentTransportOpt blah2GpuWorker blah2GpuVulkan blah2GpuResidentVulkan blah2GpuWidebandVulkan)
    if(BLAH2_TEST_PHYSICAL_GPU)
      add_test(NAME residentTransportPhysical COMMAND testResidentTransportOpt "[transport-gpu],[transport-gpu-reject]")
      set_tests_properties(residentTransportPhysical PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE
        ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
    endif()
  endif()
endif()
add_executable(testProcessingThreads
  test/unit/process/utility/TestProcessingThreads.cpp
)
target_link_libraries(testProcessingThreads PRIVATE blah2FixedExecutor)
set_target_properties(testProcessingThreads PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testProcessingThreads COMMAND testProcessingThreads)

add_executable(testAmbiguity
  test/unit/process/ambiguity/TestAmbiguity.cpp
)
target_link_libraries(testAmbiguity PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testAmbiguity PROPERTIES 
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")

add_executable(testAtscFullRemodulation
  test/unit/process/conditioning/TestAtscFullRemodulation.cpp
)
target_link_libraries(testAtscFullRemodulation PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testAtscFullRemodulation PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME atscFullRemodulation COMMAND testAtscFullRemodulation)
set_tests_properties(atscFullRemodulation PROPERTIES TIMEOUT 120)

add_executable(testOfdmAndClean
  test/unit/process/conditioning/TestOfdmAndClean.cpp
)
target_link_libraries(testOfdmAndClean PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testOfdmAndClean PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME ofdmAndClean COMMAND testOfdmAndClean)
set_tests_properties(ofdmAndClean PROPERTIES TIMEOUT 120
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")

add_executable(testFmHdReferenceConditioner
  test/unit/process/conditioning/TestFmHdReferenceConditioner.cpp
)
target_link_libraries(testFmHdReferenceConditioner PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testFmHdReferenceConditioner PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME fmHdReferenceConditioner COMMAND testFmHdReferenceConditioner)
set_tests_properties(fmHdReferenceConditioner PROPERTIES TIMEOUT 120
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")

add_executable(testAtscRemodReplay
  test/unit/process/conditioning/TestAtscRemodReplay.cpp
)
target_link_libraries(testAtscRemodReplay PRIVATE Catch2::Catch2WithMain blah2MultiIlluminatorRadar blah2CaptureCore)
set_target_properties(testAtscRemodReplay PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME atscRemodReplay COMMAND testAtscRemodReplay)
set_tests_properties(atscRemodReplay PROPERTIES TIMEOUT 120)

add_executable(testTracker
  test/unit/process/tracker/TestTracker.cpp
)
target_link_libraries(testTracker PRIVATE Catch2::Catch2WithMain blah2Tracking)
set_target_properties(testTracker PROPERTIES 
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")

add_executable(testHammingNumber
  test/unit/process/meta/TestHammingNumber.cpp
)
target_link_libraries(testHammingNumber PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testHammingNumber PROPERTIES 
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")

add_executable(testKrakenMultiChannel
  test/unit/capture/kraken/TestHeimdallFrame.cpp
  test/unit/process/conditioning/TestArrayReferenceSynthesizer.cpp
  test/unit/process/detection/TestPostClutterBootstrap.cpp
  test/unit/process/fusion/TestNoncoherent.cpp
  test/unit/process/fusion/TestCoherentBeamBank.cpp
  test/unit/process/fusion/TestBearingRefinement.cpp
  test/unit/process/fusion/TestBearingSteering.cpp
  test/unit/process/ambiguity/TestBearingManifold.cpp
  test/unit/process/ambiguity/TestResidentFusionWeights.cpp
)
target_link_libraries(testKrakenMultiChannel PRIVATE
  Catch2::Catch2WithMain blah2RadarDsp blah2Fusion blah2CaptureCore blah2FixedExecutor
)
set_target_properties(testKrakenMultiChannel PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")

# TODO: Unsure if will be using CTest.
add_test(NAME testAmbiguity COMMAND testAmbiguity)
add_test(NAME testTracker COMMAND testTracker)
add_executable(testBearingPhaseProjection
  test/bearing/TestBearingPhaseProjection.cpp)
target_link_libraries(testBearingPhaseProjection PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testBearingPhaseProjection PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME bearingPhaseProjection COMMAND testBearingPhaseProjection)
set_tests_properties(bearingPhaseProjection PROPERTIES TIMEOUT 30
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
add_executable(testSpectrum
  test/unit/process/spectrum/TestSpectrum.cpp)
target_link_libraries(testSpectrum PRIVATE Catch2::Catch2WithMain blah2RadarDsp)
set_target_properties(testSpectrum PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testSpectrum COMMAND testSpectrum)
add_executable(testSocket
  test/unit/process/utility/TestSocket.cpp
  src/process/utility/Socket.cpp)
target_link_libraries(testSocket PRIVATE Catch2::Catch2WithMain asio::asio Threads::Threads)
set_target_properties(testSocket PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testSocket COMMAND testSocket)
set_tests_properties(testSocket PROPERTIES TIMEOUT 30)
add_executable(testFftwConcurrentPlanning
  test/unit/process/utility/TestFftwConcurrentPlanning.cpp)
target_link_libraries(testFftwConcurrentPlanning PRIVATE
  Catch2::Catch2WithMain blah2RadarDsp blah2Channelizer blah2Atsc8VsbCodec Threads::Threads)
set_target_properties(testFftwConcurrentPlanning PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME fftwConcurrentPlanning COMMAND testFftwConcurrentPlanning)
set_tests_properties(fftwConcurrentPlanning PROPERTIES TIMEOUT 60
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
add_executable(testFdirFaultInjection
  test/unit/process/analysis/TestFdirFaultInjection.cpp)
target_link_libraries(testFdirFaultInjection PRIVATE
  Catch2::Catch2WithMain blah2MultiIlluminatorRadar blah2Channelizer blah2RadarDsp)
set_target_properties(testFdirFaultInjection PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME fdirFaultInjection COMMAND testFdirFaultInjection)
set_tests_properties(fdirFaultInjection PROPERTIES TIMEOUT 60
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
add_executable(testParserFuzzCorpus
  test/fuzz/TestParserFuzzCorpus.cpp)
target_link_libraries(testParserFuzzCorpus PRIVATE
  Catch2::Catch2WithMain blah2CaptureCore blah2RadarDsp blah2RapidJson)
set_target_properties(testParserFuzzCorpus PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME parserFuzzCorpus COMMAND testParserFuzzCorpus)
set_tests_properties(parserFuzzCorpus PROPERTIES TIMEOUT 60)
add_executable(testMapData test/unit/process/spectrum/TestMapData.cpp)
target_link_libraries(testMapData PRIVATE Catch2::Catch2WithMain blah2RadarData)
set_target_properties(testMapData PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testMapData COMMAND testMapData)
add_executable(testComplexCutoutRecorder
  test/unit/process/analysis/TestComplexCutoutRecorder.cpp
  src/process/analysis/ComplexCutoutRecorder.cpp)
target_link_libraries(testComplexCutoutRecorder PRIVATE Catch2::Catch2WithMain blah2RadarData)
set_target_properties(testComplexCutoutRecorder PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testComplexCutoutRecorder COMMAND testComplexCutoutRecorder)
add_executable(testReplayEchoInjector
  test/unit/process/analysis/TestReplayEchoInjector.cpp
  src/process/analysis/ReplayEchoInjector.cpp)
target_link_libraries(testReplayEchoInjector PRIVATE Catch2::Catch2WithMain blah2IqData blah2RapidJson)
set_target_properties(testReplayEchoInjector PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testReplayEchoInjector COMMAND testReplayEchoInjector)
add_executable(testDetectionMath test/unit/process/detection/TestDetectionMath.cpp)
target_link_libraries(testDetectionMath PRIVATE Catch2::Catch2WithMain blah2Detection)
set_target_properties(testDetectionMath PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testDetectionMath COMMAND testDetectionMath)
add_executable(testInterpolationSnr test/unit/process/detection/TestInterpolationSnr.cpp)
target_link_libraries(testInterpolationSnr PRIVATE blah2Detection)
set_target_properties(testInterpolationSnr PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}")
add_test(NAME testInterpolationSnr COMMAND testInterpolationSnr)
add_test(NAME testHammingNumber COMMAND testHammingNumber)
add_test(NAME testKrakenMultiChannel COMMAND testKrakenMultiChannel)
add_executable(testCr8Ingress
  test/unit/capture/cr8/TestCr8Ingress.cpp
)
target_link_libraries(testCr8Ingress PRIVATE
  Catch2::Catch2WithMain blah2Cr8Adapter blah2RadarDsp blah2Fusion blah2MultiIlluminatorRadar blah2RapidJson
)
set_target_properties(testCr8Ingress PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_TEST_UNIT_DIR}"
)
if(TARGET blah2Cr8NativeHeaderVerify)
  add_dependencies(testCr8Ingress blah2Cr8NativeHeaderVerify)
endif()
add_test(NAME cr8IngressContract COMMAND testCr8Ingress)
set_tests_properties(cr8IngressContract PROPERTIES TIMEOUT 60
  ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_CLUTTER_WORKERS=1;OPENBLAS_NUM_THREADS=1")
add_test(NAME pilotAnchorPerformance COMMAND testKrakenMultiChannel "[pilot-anchor-performance]")
set_tests_properties(pilotAnchorPerformance PROPERTIES TIMEOUT 30 LABELS "performance")
endif()
add_executable(gpuVsCpuParityCheck EXCLUDE_FROM_ALL
  tools/GpuVsCpuParityCheck.cpp)
target_link_libraries(gpuVsCpuParityCheck PRIVATE
  blah2MultiIlluminatorRadar blah2Channelizer blah2CaptureCore blah2RapidJson)
