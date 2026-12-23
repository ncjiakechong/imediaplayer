# Unit Test CMakeLists.txt for imediaplayer
# Using Google Test framework

cmake_minimum_required(VERSION 3.10)

# Find GTest package
find_package(GTest REQUIRED)
include_directories(${GTEST_INCLUDE_DIRS})

# FindGTest doesn't set gmock include dir; derive it from gtest include path
get_filename_component(_GTEST_SRC_ROOT "${GTEST_INCLUDE_DIR}/../.." ABSOLUTE)
if(EXISTS "${_GTEST_SRC_ROOT}/googlemock/include")
    include_directories("${_GTEST_SRC_ROOT}/googlemock/include")
endif()

# Include project headers
include_directories(
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
)

# Define test executable
set(UT_TARGET imediaplayer_ut)

# Source files for each module
set(KERNEL_TEST_SOURCES
    kernel/test_ieventloop.cpp
    kernel/test_ieventloop_advanced.cpp
    kernel/test_ieventdispatcher.cpp
    kernel/test_ieventsource.cpp
    kernel/test_iobject_extended.cpp
    kernel/test_itimer.cpp
    kernel/test_ievent.cpp
    kernel/test_icoreapplication.cpp
    kernel/test_ivariant.cpp
    kernel/test_ideadlinetimer.cpp
    kernel/test_icoreposix.cpp
    kernel/test_iwakeup.cpp
    kernel/test_ipoll.cpp
)

set(THREAD_TEST_SOURCES
    thread/test_imutex.cpp
    thread/test_icondition.cpp
    thread/test_iatomic.cpp
    thread/test_isemaphore.cpp
    thread/test_ithread_basic.cpp
    thread/test_ithread_advanced.cpp
)

set(INC_TEST_SOURCES
    inc/test_iincserver.cpp
    inc/test_iinctagstruct.cpp
    inc/test_itcpdevice.cpp
    inc/test_iincengine.cpp
    inc/test_iincmessage.cpp
    inc/test_inc_integration.cpp
    inc/test_iincerror.cpp
    inc/test_iincconfig.cpp
    inc/test_iinchandshake_enhanced.cpp
    inc/test_iinccontext.cpp
    inc/test_inc_reconnection.cpp
    inc/test_iincprotocol.cpp
    inc/test_irtpdevice.cpp
    inc/test_iudpclientdevice.cpp
    inc/test_iincrouter.cpp
    inc/test_inc_admission.cpp
)

set(IO_TEST_SOURCES
    io/test_iiodevice.cpp
    io/test_iiodevice_extended.cpp
    io/test_iiodevice_extended2.cpp
    io/test_imemblockq.cpp
    io/test_ilog.cpp
    io/test_ilog_extended.cpp
    io/test_imemblock.cpp
    io/test_imemimport.cpp
    io/test_imemblock_extended.cpp
    io/test_isharemem.cpp
    io/test_imcalign.cpp
    io/test_imemchunk_safe.cpp
    io/test_iurl_extended.cpp
)

set(UTILS_TEST_SOURCES
    utils/test_ifreelist.cpp
    utils/test_istring.cpp
    utils/test_istring_extended.cpp
    utils/test_ibytearray.cpp
    utils/test_ibytearray_extended.cpp
    utils/test_ibytearray_coverage.cpp
    utils/test_ichar.cpp
    utils/test_ichar_extended.cpp
    utils/test_idate.cpp
    utils/test_idatetime_extended.cpp
    utils/test_isize.cpp
    utils/test_ipoint.cpp
    utils/test_irect.cpp
    utils/test_irect_extended.cpp
    utils/test_ivarlengtharray.cpp
    utils/test_iurl.cpp
    utils/test_ilocale.cpp
    utils/test_ilocale_extended.cpp
    utils/test_isharedptr.cpp
    utils/test_iregularexpression.cpp
    utils/test_ibitarray.cpp
    utils/test_ilatin1stringmatcher.cpp
    utils/test_ibytearraymatcher.cpp
    utils/test_istringmatcher.cpp
    utils/test_iarraydata.cpp
    utils/test_ihashfunctions.cpp
    utils/test_ivariant_extended.cpp
)

set(GLOBAL_TEST_SOURCES
    global/test_global.cpp
)

# Multimedia tests are only built when the multimedia library is available
# (it depends on GStreamer). Detected here so the sources can be added to the
# executable before add_executable() below.
find_package(PkgConfig)
pkg_check_modules(GST_PKG gstreamer-1.0)
set(MULTIMEDIA_TEST_SOURCES)
if (DEFINED GST_PKG_INCLUDE_DIRS AND DEFINED GST_PKG_LDFLAGS)
    set(MULTIMEDIA_TEST_SOURCES
        multimedia/test_iaudioformat.cpp
        multimedia/test_imediatimerange.cpp
        multimedia/test_imediaobject.cpp
        multimedia/test_gstreamer_regressions.cpp
    )
endif()

# Main test runner
set(MAIN_SOURCE
    ut_main.cpp
)

# Collect all test sources
set(ALL_TEST_SOURCES
    ${MAIN_SOURCE}
    ${KERNEL_TEST_SOURCES}
    ${THREAD_TEST_SOURCES}
    ${INC_TEST_SOURCES}
    ${IO_TEST_SOURCES}
    ${UTILS_TEST_SOURCES}
    ${GLOBAL_TEST_SOURCES}
    ${MULTIMEDIA_TEST_SOURCES}
)

# Create test executable
add_executable(${UT_TARGET} ${ALL_TEST_SOURCES})

# Link against project library and GTest
# Note: NOT linking gtest_main because we have custom main in ut_main.cpp
# pthread and glib are propagated transitively (PUBLIC) from icore, and
# GTest::gtest brings Threads::Threads, so they are not repeated here.
target_link_libraries(${UT_TARGET}
    icore
    GTest::gmock
    GTest::gtest
)

# Check for GLib
find_package(PkgConfig)
pkg_check_modules(GLIB_PKG glib-2.0)
if (DEFINED GLIB_PKG_INCLUDE_DIRS AND DEFINED GLIB_PKG_LDFLAGS)
    add_definitions(-DIBUILD_HAVE_GLIB)
    include_directories(${GLIB_PKG_INCLUDE_DIRS})
    # glib is linked transitively via icore (PUBLIC); linking it again here
    # produces a duplicate-library warning from the macOS linker.
endif()

# Link multimedia library if available (depends on GStreamer)
pkg_check_modules(GST_PKG gstreamer-1.0)
if (DEFINED GST_PKG_INCLUDE_DIRS AND DEFINED GST_PKG_LDFLAGS)
    pkg_check_modules(GST_TEST REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-audio-1.0)
    target_link_libraries(${UT_TARGET} imultimedia PkgConfig::GST_TEST)
    target_compile_definitions(${UT_TARGET} PRIVATE IX_TEST_MULTIMEDIA)
endif()

# Enable testing
enable_testing()
add_test(NAME ${UT_TARGET} COMMAND ${UT_TARGET})
add_test(NAME regression_tests COMMAND ${UT_TARGET} --gtest_filter=*Regression.*)
if(TARGET imultimedia)
    add_test(NAME multimedia_codec_tests COMMAND ${UT_TARGET}
        --gtest_filter=GStreamerVideoRegression.*:GStreamerRegression.*)
    set_tests_properties(multimedia_codec_tests PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "IX_REQUIRE_VIDEO_CODECS=1"
        FAIL_REGULAR_EXPRESSION "\\[  SKIPPED \\]")
    add_test(NAME multimedia_missing_codecs_rejected COMMAND ${CMAKE_COMMAND} -E env
        "GST_PLUGIN_SYSTEM_PATH_1_0=" "GST_PLUGIN_PATH_1_0="
        "GST_REGISTRY_1_0=${CMAKE_CURRENT_BINARY_DIR}/missing-codecs-registry.bin"
        "IX_REQUIRE_VIDEO_CODECS=1" $<TARGET_FILE:${UT_TARGET}>
        --gtest_filter=GStreamerVideoRegression.InterFrameEncodersDrainEveryAcceptedFrame)
    set_tests_properties(multimedia_missing_codecs_rejected PROPERTIES TIMEOUT 30 WILL_FAIL TRUE)
endif()
add_test(NAME memimport_regression_tests COMMAND ${UT_TARGET} --gtest_filter=MemImportRegression.*)
set_tests_properties(memimport_regression_tests PROPERTIES TIMEOUT 30)
set_tests_properties(regression_tests PROPERTIES TIMEOUT 60)
add_test(NAME inc_lifecycle_tests COMMAND ${UT_TARGET} --gtest_filter=*Disconnect*:*Reconnect*:*Router*)
set_tests_properties(${UT_TARGET} PROPERTIES TIMEOUT 180)
set_tests_properties(inc_lifecycle_tests PROPERTIES TIMEOUT 120)
add_test(NAME external_consumer_test COMMAND ${CMAKE_COMMAND}
    -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
    -DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/external_consumer
    -DCXX_COMPILER=${CMAKE_CXX_COMPILER}
    -P ${CMAKE_SOURCE_DIR}/test/external_consumer/run.cmake)
set_tests_properties(external_consumer_test PROPERTIES TIMEOUT 600)

# Install target
install(TARGETS ${UT_TARGET} DESTINATION bin)
