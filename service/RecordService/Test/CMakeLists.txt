cmake_minimum_required(VERSION 3.16)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(RecordingTests LANGUAGES CXX)
    enable_testing()
    find_package(Threads REQUIRED)
    include("${CMAKE_CURRENT_LIST_DIR}/../../../utils/threading/ThreadSupport.cmake")
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../../config" "${CMAKE_CURRENT_BINARY_DIR}/config")
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/ffmpeg"
        "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg")
endif()

add_subdirectory(FileIO)
unset(RECORDING_FFMPEG)
unset(RECORDING_FFMPEG CACHE)
if(PACKETIA_FFMPEG_ROOT)
    find_program(RECORDING_FFMPEG NAMES ffmpeg
        PATHS "${PACKETIA_FFMPEG_ROOT}/bin" NO_DEFAULT_PATH)
else()
    find_program(RECORDING_FFMPEG NAMES ffmpeg)
endif()
if(RECORDING_FFMPEG)
    set(RECORDING_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/recording-fixture.mp4")
    add_test(NAME recording_fixture COMMAND ${RECORDING_FFMPEG} -hide_banner -loglevel error -y
        -f lavfi -i testsrc2=size=160x120:rate=25 -f lavfi -i sine=frequency=440:sample_rate=44100
        -t 2 -c:v libx264 -preset ultrafast -bf 0 -g 25 -pix_fmt yuv420p -c:a aac -ac 2
        ${RECORDING_FIXTURE})
    set_tests_properties(recording_fixture PROPERTIES FIXTURES_SETUP recording_media TIMEOUT 30)
    add_executable(test_mp4_reader test_mp4_reader.cpp ../Mp4Reader.cpp ../LocalFileIO.cpp)
    target_compile_features(test_mp4_reader PRIVATE cxx_std_17)
    target_include_directories(test_mp4_reader PRIVATE .. ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(test_mp4_reader PRIVATE ${FFMPEG_LIBRARIES})
    if(MSVC)
        target_compile_options(test_mp4_reader PRIVATE /utf-8)
    endif()
    add_test(NAME mp4_reader COMMAND test_mp4_reader "${RECORDING_FIXTURE}")
    set_tests_properties(mp4_reader PROPERTIES FIXTURES_REQUIRED recording_media TIMEOUT 30)
    set(RECORDING_FRAGMENTED_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/reader-fragmented.mp4")
    add_test(NAME mp4_reader_fragmented_fixture COMMAND ${RECORDING_FFMPEG}
        -hide_banner -loglevel error -y -i ${RECORDING_FIXTURE} -map 0 -c copy
        -movflags frag_keyframe+delay_moov+default_base_moof ${RECORDING_FRAGMENTED_FIXTURE})
    set_tests_properties(mp4_reader_fragmented_fixture PROPERTIES
        FIXTURES_REQUIRED recording_media FIXTURES_SETUP reader_fragmented TIMEOUT 30)
    add_test(NAME mp4_reader_fragmented COMMAND test_mp4_reader "${RECORDING_FRAGMENTED_FIXTURE}")
    set_tests_properties(mp4_reader_fragmented PROPERTIES FIXTURES_REQUIRED reader_fragmented TIMEOUT 30)
    # Exercise the actual recorder and muxer without the unrelated network stack.
    add_executable(test_recording test_recording.cpp
        ../Mp4Recorder.cpp ../Mp4Writer.cpp ../LocalFileIO.cpp)
    target_compile_features(test_recording PRIVATE cxx_std_17)
    target_include_directories(test_recording PRIVATE
        .. ../../../media/core ../../../media/routing ../../../media/types ../../../Common/memory
        ../../../log ../../../utils ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(test_recording PRIVATE ${FFMPEG_LIBRARIES} packetia_threads)
    if(MSVC)
        target_compile_options(test_recording PRIVATE /utf-8)
    endif()
    add_test(NAME test_recording COMMAND test_recording "${RECORDING_FIXTURE}")
    set_tests_properties(test_recording PROPERTIES FIXTURES_REQUIRED recording_media TIMEOUT 30)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    get_filename_component(PACKETIA_RECORD_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
    if(NOT TARGET packetia_monitoring)
        add_subdirectory("${PACKETIA_RECORD_ROOT}/monitoring" monitoring-library)
    endif()
    add_library(recording_test_pipeline STATIC
        ../RecordingService.cpp ../RecordingDispatcher.cpp ../RecordingSession.cpp ../RecordingInstance.cpp
        ../Mp4Recorder.cpp ../Mp4Writer.cpp ../LocalFileIO.cpp
        ${PACKETIA_RECORD_ROOT}/media/routing/EncodedFrameRouter.cpp
        ${PACKETIA_RECORD_ROOT}/utils/WorkerRegistry.cpp
        ${PACKETIA_RECORD_ROOT}/utils/ShardedWorkerPool.cpp
        ${PACKETIA_RECORD_ROOT}/utils/MediaLatency.cpp)
    target_include_directories(recording_test_pipeline PUBLIC
        .. ${PACKETIA_RECORD_ROOT} ${PACKETIA_RECORD_ROOT}/service ${PACKETIA_RECORD_ROOT}/media
        ${PACKETIA_RECORD_ROOT}/media/core ${PACKETIA_RECORD_ROOT}/log ${PACKETIA_RECORD_ROOT}/utils
        ${PACKETIA_RECORD_ROOT}/service/core
        ${PACKETIA_RECORD_ROOT}/media/routing
        ${PACKETIA_RECORD_ROOT}/media/types
        ${PACKETIA_RECORD_ROOT}/Common/memory)
    target_link_libraries(recording_test_pipeline PUBLIC packetia_config ${FFMPEG_LIBRARIES} packetia_threads packetia_monitoring)
    add_executable(test_recording_control test_recording_control.cpp)
    target_link_libraries(test_recording_control PRIVATE recording_test_pipeline)
    if(TARGET packetia_room_recording)
        target_link_libraries(test_recording_control PRIVATE packetia_room_recording)
    else()
        target_sources(test_recording_control PRIVATE ../RoomRecordingManager.cpp)
    endif()
    add_test(NAME recording_control COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_LIST_DIR}/verify_recording_control.py
        $<TARGET_FILE:test_recording_control> ${RECORDING_FIXTURE} ${RECORDING_FFMPEG}
        ${CMAKE_CURRENT_BINARY_DIR}/recording-control-artifacts)
    set_tests_properties(recording_control PROPERTIES FIXTURES_REQUIRED recording_media TIMEOUT 150)
    add_executable(test_segmented_recording test_segmented_recording.cpp)
    target_link_libraries(test_segmented_recording PRIVATE recording_test_pipeline)
    add_test(NAME segmented_recording COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_LIST_DIR}/verify_segmented_recording.py
        $<TARGET_FILE:test_segmented_recording> ${RECORDING_FIXTURE} ${RECORDING_FFMPEG}
        ${CMAKE_CURRENT_BINARY_DIR}/segmented-recording-artifacts)
    set_tests_properties(segmented_recording PROPERTIES FIXTURES_REQUIRED recording_media TIMEOUT 150)
else()
    message(FATAL_ERROR
        "Recording integration tests require ffmpeg with libx264 and AAC encoding support. "
        "For PACKETIA_FFMPEG_ROOT, build with scripts/build_ffmpeg.py --programs --codec-library x264 --enable-gpl; "
        "otherwise install ffmpeg on PATH or disable PACKETIA_BUILD_RECORDING_TESTS.")
endif()
