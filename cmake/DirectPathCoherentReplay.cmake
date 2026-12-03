# Offline replay; no live workers.
if(NOT TARGET blah2DirectPathCoherentReplay)
  add_library(blah2DirectPathCoherentReplay STATIC
    ${PROJECT_ROOT}/src/process/integration/DirectPathCoherentReplay.cpp
    ${PROJECT_ROOT}/src/process/integration/DirectPathCoherentIq.cpp
    ${PROJECT_ROOT}/src/process/analysis/ResidentReplaySnapshot.cpp
    ${PROJECT_ROOT}/src/process/ambiguity/GpuResidentWire.cpp)
  target_compile_features(blah2DirectPathCoherentReplay PUBLIC cxx_std_17)
  target_include_directories(blah2DirectPathCoherentReplay PUBLIC ${PROJECT_ROOT}/src)
  target_link_libraries(blah2DirectPathCoherentReplay PUBLIC blah2RadarData blah2FixedExecutor blah2RadarDsp blah2Detection)
  target_link_libraries(blah2DirectPathCoherentReplay PRIVATE blah2RapidJson)
  add_executable(directPathCoherentReplayInspect
    ${PROJECT_ROOT}/tools/DirectPathCoherentReplayInspect.cpp)
  target_link_libraries(directPathCoherentReplayInspect PRIVATE blah2DirectPathCoherentReplay blah2RapidJson
    blah2MultiIlluminatorRadar blah2Channelizer)
  if(TARGET blah2CaptureCore)
    target_link_libraries(directPathCoherentReplayInspect PRIVATE blah2CaptureCore)
  else()
    # SDK-free tools use the same RecordingReader, never a format reimplementation.
    target_sources(directPathCoherentReplayInspect PRIVATE
      ${PROJECT_ROOT}/src/capture/Recording.cpp ${PROJECT_ROOT}/src/capture/kraken/HeimdallFrame.cpp)
  endif()
  add_executable(residentWeakEvidenceScore ${PROJECT_ROOT}/tools/ResidentWeakEvidenceScore.cpp)
  target_link_libraries(residentWeakEvidenceScore PRIVATE blah2DirectPathCoherentReplay blah2RapidJson)
  add_executable(residentSnapshotGeometry ${PROJECT_ROOT}/tools/ResidentSnapshotGeometry.cpp)
  target_link_libraries(residentSnapshotGeometry PRIVATE blah2DirectPathCoherentReplay blah2RapidJson)
  add_executable(wienerHopfReplayInspect
    ${PROJECT_ROOT}/tools/WienerHopfReplayInspect.cpp)
  target_link_libraries(wienerHopfReplayInspect PRIVATE blah2DirectPathCoherentReplay)
  if(BUILD_TESTING)
    foreach(test IN ITEMS ResidentWeakEvidenceScore DirectPathCoherentReplay)
      add_executable(test${test} ${PROJECT_ROOT}/test/unit/process/analysis/Test${test}.cpp)
      target_include_directories(test${test} PRIVATE ${PROJECT_ROOT}/src/process/ambiguity ${PROJECT_ROOT}/test/gpu)
      target_link_libraries(test${test} PRIVATE blah2DirectPathCoherentReplay)
    endforeach()
    target_include_directories(testResidentWeakEvidenceScore PRIVATE ${PROJECT_ROOT}/tools)
    add_executable(generateCoherentSnapshotFixture
      ${PROJECT_ROOT}/test/unit/process/analysis/GenerateCoherentSnapshotFixture.cpp)
    target_include_directories(generateCoherentSnapshotFixture PRIVATE ${PROJECT_ROOT}/src/process/ambiguity ${PROJECT_ROOT}/test/gpu)
    target_link_libraries(generateCoherentSnapshotFixture PRIVATE blah2DirectPathCoherentReplay)
    add_executable(testRangeMigrationReplay
      ${PROJECT_ROOT}/test/unit/process/analysis/TestRangeMigrationReplay.cpp)
    target_link_libraries(testRangeMigrationReplay PRIVATE blah2RadarDsp)
    add_test(NAME rangeMigrationReplayCpuContract COMMAND testRangeMigrationReplay)
    set_tests_properties(rangeMigrationReplayCpuContract PROPERTIES TIMEOUT 20)
    add_executable(testCoherentReduction ${PROJECT_ROOT}/test/unit/process/analysis/TestCoherentReduction.cpp)
    target_link_libraries(testCoherentReduction PRIVATE blah2RadarDsp blah2FixedExecutor)
    add_test(NAME coherentReductionCpuContract COMMAND testCoherentReduction)
    set_tests_properties(coherentReductionCpuContract PROPERTIES TIMEOUT 20
      ENVIRONMENT "VECTORWARP_BENCH_RANGE_WORKERS=0;OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
    add_test(NAME coherentOfflineCpuPerformance COMMAND testCoherentReduction --offline-cpu-performance)
    set_tests_properties(coherentOfflineCpuPerformance PROPERTIES TIMEOUT 120 LABELS "offline;performance"
      ENVIRONMENT "VECTORWARP_BENCH_RANGE_WORKERS=0;OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
    add_executable(testCoherentCfarUnion ${PROJECT_ROOT}/test/unit/process/analysis/TestCoherentCfarUnion.cpp)
    target_link_libraries(testCoherentCfarUnion PRIVATE blah2DirectPathCoherentReplay blah2Tracking)
    add_test(NAME coherentCfarUnionCpuContract COMMAND testCoherentCfarUnion)
    set_tests_properties(coherentCfarUnionCpuContract PROPERTIES TIMEOUT 30
      ENVIRONMENT "VECTORWARP_BENCH_RANGE_WORKERS=0;VECTORWARP_FFTW_PLAN=estimate;OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
    add_test(NAME coherentSpatialPreparationPerformance COMMAND testCoherentReduction --spatial-preparation-benchmark)
    set_tests_properties(coherentSpatialPreparationPerformance PROPERTIES TIMEOUT 30 LABELS "offline;performance"
      ENVIRONMENT "OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
    add_test(NAME residentWeakEvidenceScoreCpuContract COMMAND testResidentWeakEvidenceScore)
    set_tests_properties(residentWeakEvidenceScoreCpuContract PROPERTIES TIMEOUT 10)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME coherentFullSearchCliContract COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_ROOT}/test/unit/process/analysis/TestCoherentFullSearchCli.py
        $<TARGET_FILE:directPathCoherentReplayInspect> $<TARGET_FILE:generateCoherentSnapshotFixture>)
      set_tests_properties(coherentFullSearchCliContract PROPERTIES TIMEOUT 120)
      add_test(NAME residentWeakEvidenceScoreCliContract COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_ROOT}/test/unit/process/analysis/TestResidentWeakEvidenceScoreCli.py
        $<TARGET_FILE:residentWeakEvidenceScore> $<TARGET_FILE:testResidentWeakEvidenceScore>)
      set_tests_properties(residentWeakEvidenceScoreCliContract PROPERTIES TIMEOUT 30)
      add_test(NAME residentTruthLabelsContract COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_ROOT}/test/script/test_map_resident_truth_labels.py
        $<TARGET_FILE:residentSnapshotGeometry> $<TARGET_FILE:testResidentWeakEvidenceScore>)
      set_tests_properties(residentTruthLabelsContract PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME directPathCoherentReplayCpuContract COMMAND testDirectPathCoherentReplay)
    set_tests_properties(directPathCoherentReplayCpuContract PROPERTIES TIMEOUT 10)
    add_test(NAME adaptiveCoherentObservationPerformance
      COMMAND testDirectPathCoherentReplay --adaptive-observation-performance)
    # Both capacity tiers have registered exact mixed-geometry acceptance.
    # The lower tier does not establish the separate 40-ms runtime property.
    set_tests_properties(adaptiveCoherentObservationPerformance PROPERTIES TIMEOUT 30 LABELS "performance;lower-resource-cost"
      ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_BENCH_RANGE_WORKERS=0;OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
    add_test(NAME adaptiveCoherentObservationLive40Performance
      COMMAND testDirectPathCoherentReplay --adaptive-observation-performance-workers 4)
    set_tests_properties(adaptiveCoherentObservationLive40Performance PROPERTIES TIMEOUT 30 LABELS "performance;live-40-ms"
      ENVIRONMENT "VECTORWARP_FFTW_PLAN=estimate;VECTORWARP_BENCH_RANGE_WORKERS=0;OMP_NUM_THREADS=1;OPENBLAS_NUM_THREADS=1")
  endif()
endif()
