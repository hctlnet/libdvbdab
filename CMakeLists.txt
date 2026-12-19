cmake_minimum_required(VERSION 3.20)

# A build of its own (not as part of another project) takes GCC 15 from
# /usr/local when it is there and no compiler was chosen (-DCMAKE_CXX_COMPILER
# or CXX in the environment)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT DEFINED CMAKE_CXX_COMPILER
   AND NOT DEFINED ENV{CXX} AND EXISTS /usr/local/gcc-15/bin/g++)
    set(CMAKE_C_COMPILER /usr/local/gcc-15/bin/gcc)
    set(CMAKE_CXX_COMPILER /usr/local/gcc-15/bin/g++)
endif()

project(libdvbdab LANGUAGES C CXX)

# C++17 is what the library needs (built with GCC 10 to 15, clang 14 to 18)
if(NOT DEFINED CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 17)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Without a build type the compiler does not optimize at all
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

# The library and its tests build without a warning under these; turn them
# off for a compiler that knows better
option(DVBDAB_WARNINGS "Build with -Wall -Wextra" ON)
if(DVBDAB_WARNINGS AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_compile_options(-Wall -Wextra)
endif()

# -DDVBDAB_FUZZ=ON: a fuzzing build - every checksum counts as right (see
# CHECKSUMS_CHECKED in src/utils/crc_utils.hpp), the harnesses in fuzz/ are
# linked with libFuzzer when the compiler is clang. Never for a library to
# install. See fuzz/README.md.
option(DVBDAB_FUZZ "Fuzzing build: checksums count as right" OFF)
set(DVBDAB_LIBFUZZER OFF)
if(DVBDAB_FUZZ)
    add_compile_definitions(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # libFuzzer: the library too is built with its coverage counters
        set(DVBDAB_LIBFUZZER ON)
        add_compile_options(-fsanitize=fuzzer-no-link)
    endif()
endif()

# -DDVBDAB_SANITIZE=ON: library, tools and tests with AddressSanitizer and
# UBSan (for the tests and the fuzz harnesses; not for a library to install)
option(DVBDAB_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(DVBDAB_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# Include directories for the new library structure
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)

# Find required libraries
find_package(PkgConfig REQUIRED)
pkg_check_modules(PUGIXML REQUIRED pugixml)

# ============================================================================
# Main libdvbdab static library
# ============================================================================
add_library(dvbdab STATIC
    src/parsers/udp_extractor.cpp
    src/parsers/packet_decoder.cpp
    src/parsers/spi_parser.cpp
    src/parsers/ehb_parser.cpp
    src/parsers/spi_si_parser.cpp
    src/parsers/pf_reassembler.cpp
    src/ensemble_manager.cpp
    src/dab_parser.cpp
    src/dab_tables.cpp
    src/dab_stream_parser.cpp
    src/discover.cpp
    src/logging.cpp
    src/output/dabplus_decoder.cpp
    src/output/dab_mp2_decoder.cpp
    src/output/pad_decoder.cpp
    src/output/charsets.cpp
    src/output/rds_uecp.cpp
    src/output/ts_muxer.cpp
    src/output/ts_tables.cpp
    src/output/dab_stream_processor.cpp
    src/output/logo_store.cpp
    src/output/aac_transcoder.cpp
    src/utils/rs_dabplus.cpp
    src/ts_scanner.cpp
    src/dvbdab_c.cpp
    src/etina_pipeline.cpp
)
target_include_directories(dvbdab PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PUGIXML_INCLUDE_DIRS}
)
find_package(ZLIB REQUIRED)
target_link_libraries(dvbdab pthread ZLIB::ZLIB ${PUGIXML_LIBRARIES})

# DAB+ transcoding (DVBDAB_AAC_TRANSCODE): the 960-sample AUs are decoded with
# SBR/PS and encoded again as AAC-LC by libavcodec. The decoder
# (DVBDAB_AAC_DECODER): FFMPEG - the AAC decoder of libavcodec, which decodes
# HE-AAC with 960-sample frames from FFmpeg 9.0 on (libavcodec 63); FAAD2 -
# faad2 (GPL version 2 or later, which goes with the GPL of the library);
# AUTO (the default) - FFmpeg when the libavcodec found is 63 or later, else
# faad2. -DDVBDAB_TRANSCODE=AUTO (built in when a decoder and libavcodec are
# found), ON (they must be there) or OFF. Without it DAB+ comes out as it is
# (ADTS or LATM), and a player that takes its frames of 960 samples for 1024
# plays it too slow.
set(DVBDAB_TRANSCODE "AUTO" CACHE STRING "DAB+ transcoding with libavcodec: AUTO, ON or OFF")
set_property(CACHE DVBDAB_TRANSCODE PROPERTY STRINGS AUTO ON OFF)
set(DVBDAB_AAC_DECODER "AUTO" CACHE STRING "Decoder of DAB+ for transcoding: AUTO, FFMPEG (FFmpeg 9 or later) or FAAD2")
set_property(CACHE DVBDAB_AAC_DECODER PROPERTY STRINGS AUTO FFMPEG FAAD2)
set(DVBDAB_PC_LIBS "")
if(NOT DVBDAB_TRANSCODE STREQUAL "OFF")
    pkg_check_modules(LIBAV QUIET libavcodec libavutil)
    set(DVBDAB_DEC "")
    if(LIBAV_FOUND)
        string(REGEX MATCH "^[0-9]+" DVBDAB_LAVC_MAJOR "${LIBAV_libavcodec_VERSION}")
        if(DVBDAB_AAC_DECODER STREQUAL "FFMPEG" AND DVBDAB_LAVC_MAJOR LESS 63)
            message(FATAL_ERROR "DVBDAB_AAC_DECODER=FFMPEG needs libavcodec 63 (FFmpeg 9) or later, "
                                "found ${LIBAV_libavcodec_VERSION}")
        endif()
        if(NOT DVBDAB_AAC_DECODER STREQUAL "FAAD2" AND DVBDAB_LAVC_MAJOR GREATER_EQUAL 63)
            set(DVBDAB_DEC "FFMPEG")
        elseif(NOT DVBDAB_AAC_DECODER STREQUAL "FFMPEG")
            pkg_check_modules(FAAD2 QUIET faad2)
            if(FAAD2_FOUND)
                set(DVBDAB_DEC "FAAD2")
            endif()
        endif()
    endif()
    if(DVBDAB_DEC)
        target_compile_definitions(dvbdab PRIVATE DVBDAB_WITH_TRANSCODE)
        set(DVBDAB_DEC_LIBS "")
        set(DVBDAB_DEC_LDFLAGS "")
        if(DVBDAB_DEC STREQUAL "FAAD2")
            target_compile_definitions(dvbdab PRIVATE DVBDAB_DECODER_FAAD2)
            target_include_directories(dvbdab PRIVATE ${FAAD2_INCLUDE_DIRS})
            set(DVBDAB_DEC_LIBS ${FAAD2_LINK_LIBRARIES})
            set(DVBDAB_DEC_LDFLAGS ${FAAD2_LDFLAGS})
        endif()
        target_include_directories(dvbdab PRIVATE ${LIBAV_INCLUDE_DIRS})
        # the headers of that libavcodec first: another FFmpeg in a default
        # include directory (/usr/local/include) must not shadow them. Not
        # for /usr/include itself (FFmpeg of Alpine): -isystem puts it before
        # the C++ headers, whose #include_next <stdlib.h> then finds nothing
        pkg_get_variable(DVBDAB_AVCODEC_INCDIR libavcodec includedir)
        if(DVBDAB_AVCODEC_INCDIR AND NOT DVBDAB_AVCODEC_INCDIR STREQUAL "/usr/include")
            target_compile_options(dvbdab BEFORE PRIVATE "SHELL:-isystem ${DVBDAB_AVCODEC_INCDIR}")
        endif()
        target_link_libraries(dvbdab ${DVBDAB_DEC_LIBS} ${LIBAV_LINK_LIBRARIES})
        # dvbdab.pc: what it was built against (a static library: its users
        # link these), not a pkg-config lookup of theirs
        string(JOIN " " DVBDAB_PC_LIBS ${DVBDAB_DEC_LDFLAGS} ${LIBAV_LDFLAGS})
        set(DVBDAB_PC_LIBS " ${DVBDAB_PC_LIBS}")
        if(DVBDAB_DEC STREQUAL "FAAD2")
            message(STATUS "DAB+ transcoding: decoder faad2 ${FAAD2_VERSION}, encoder libavcodec ${LIBAV_libavcodec_VERSION}")
        else()
            message(STATUS "DAB+ transcoding: decoder and encoder libavcodec ${LIBAV_libavcodec_VERSION}")
        endif()
    elseif(DVBDAB_TRANSCODE STREQUAL "AUTO")
        message(WARNING "DAB+ transcoding is not built in: no libavcodec (with libavutil), or one before 63 "
                        "(FFmpeg 9) and no faad2. -DDVBDAB_TRANSCODE=OFF says that this is meant.")
    else()
        message(FATAL_ERROR "DVBDAB_TRANSCODE=${DVBDAB_TRANSCODE}, but there is no libavcodec (with libavutil), "
                            "or one before 63 (FFmpeg 9) and no faad2 (DVBDAB_AAC_DECODER=${DVBDAB_AAC_DECODER})")
    endif()
else()
    message(STATUS "DAB+ transcoding: off")
endif()
target_link_directories(dvbdab PUBLIC ${PUGIXML_LIBRARY_DIRS})
# linked into position independent executables (tvheadend links with -pie),
# also with compilers that do not build PIE by default
set_target_properties(dvbdab PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ============================================================================
# Standalone tools (only build when this is the top-level project)
# ============================================================================
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)

# The IPv4 input (DVBDAB_FORMAT_IPV4), fed from an MPE capture (astra1-wdr.ts)
add_executable(test_ipv4_input
    tests/test_ipv4_input.cpp
)
target_link_libraries(test_ipv4_input dvbdab)

# Test ensemble discovery (full pipeline)
add_executable(test_ensemble_discovery
    tests/test_ensemble_discovery.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/pf_reassembler.cpp
    src/ensemble_manager.cpp
    src/dab_parser.cpp
    src/dab_tables.cpp
    src/output/charsets.cpp
    src/dab_stream_parser.cpp
    src/logging.cpp
)

# Test the IPv4 checks of the UDP extraction (damaged headers, non-DAB streams)
add_executable(test_ip_checks
    tests/test_ip_checks.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/pf_reassembler.cpp
    src/ensemble_manager.cpp
    src/dab_parser.cpp
    src/dab_tables.cpp
    src/output/charsets.cpp
    src/dab_stream_parser.cpp
    src/logging.cpp
)

# Test the E1 sync search of the ETI-NA pipeline
add_executable(test_etina_sync
    tests/test_etina_sync.cpp
    src/etina_pipeline.cpp
)

# Test DabStreamProcessor (full pipeline)
add_executable(test_stream_processor
    tests/test_stream_processor.cpp
    src/output/ts_muxer.cpp
    src/output/ts_tables.cpp
    src/output/dab_stream_processor.cpp
    src/output/logo_store.cpp
    src/output/aac_transcoder.cpp
    src/utils/rs_dabplus.cpp
    src/output/dabplus_decoder.cpp
    src/output/dab_mp2_decoder.cpp
    src/output/pad_decoder.cpp
    src/output/charsets.cpp
    src/output/rds_uecp.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/packet_decoder.cpp
    src/parsers/ehb_parser.cpp
    src/parsers/spi_si_parser.cpp
    src/parsers/pf_reassembler.cpp
    src/ensemble_manager.cpp
    src/dab_parser.cpp
    src/dab_tables.cpp
    src/dab_stream_parser.cpp
    src/logging.cpp
)
target_link_libraries(test_stream_processor ZLIB::ZLIB)

# Test packet mode extraction (EPG/data services)
add_executable(test_packet_mode
    tests/test_packet_mode.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/packet_decoder.cpp
    src/parsers/pf_reassembler.cpp
    src/ensemble_manager.cpp
    src/dab_parser.cpp
    src/dab_tables.cpp
    src/output/charsets.cpp
    src/dab_stream_parser.cpp
    src/logging.cpp
)
target_link_libraries(test_packet_mode ZLIB::ZLIB)

# Test FCT gap analysis - standalone (exact copy from check_fct_direct.cpp)
add_executable(test_fct_gaps
    tests/test_fct_gaps.cpp
)

# Test full library pipeline: MPE capture → UdpExtractor → EdiParser → ETI frames
add_executable(test_eti_output
    tests/test_eti_output.cpp
    src/parsers/udp_extractor.cpp
    tools/edi_parser.cpp
)

# Test superframe sync detection and firecode verification
add_executable(test_superframe_sync
    tests/test_superframe_sync.cpp
    src/parsers/udp_extractor.cpp
    tools/edi_parser.cpp
)

# Test audio extraction from DAB/DAB+ subchannels
add_executable(test_audio_extract
    tests/test_audio_extract.cpp
    src/parsers/udp_extractor.cpp
    tools/edi_parser.cpp
    src/output/dabplus_decoder.cpp
    src/utils/rs_dabplus.cpp
    src/output/pad_decoder.cpp
    src/output/charsets.cpp
    src/output/rds_uecp.cpp
    src/output/dab_mp2_decoder.cpp
    src/logging.cpp
)
target_link_libraries(test_audio_extract ZLIB::ZLIB)

# Detect subchannel type (DAB+ vs DAB/MP2 vs DATA)
add_executable(test_subch_type
    tests/test_subch_type.cpp
    src/parsers/udp_extractor.cpp
    tools/edi_parser.cpp
)

# Test TsScanner - auto-detect DAB ensembles from raw TS
add_executable(test_ts_scanner
    tests/test_ts_scanner.cpp
)
target_link_libraries(test_ts_scanner dvbdab)

# Test ETI-NA pipeline - modular E1 to ETI-NI conversion
add_executable(test_etina_pipeline
    tests/test_etina_pipeline.cpp
    src/etina_pipeline.cpp
)

# Test ETI-NA C API streamer
add_executable(test_etina_streamer
    tests/test_etina_streamer.cpp
)
target_link_libraries(test_etina_streamer dvbdab)

# Test TSNI C API streamer
add_executable(test_tsni_streamer
    tests/test_tsni_streamer.cpp
)
target_link_libraries(test_tsni_streamer dvbdab)

# Test SPI parser (EPG schedule extraction)
add_executable(test_spi_parser
    tests/test_spi_parser.cpp
)
target_link_libraries(test_spi_parser dvbdab)

# Test EHB parser (DAB EPG binary format)
add_executable(test_ehb_parser
    tests/test_ehb_parser.cpp
)
target_link_libraries(test_ehb_parser dvbdab)

# Test EHB file parsing (standalone file test)
add_executable(test_ehb_file
    tests/test_ehb_file.cpp
)
target_link_libraries(test_ehb_file dvbdab)

# Test EHB to EIT injection
add_executable(test_ehb_eit
    tests/test_ehb_eit.cpp
)
target_link_libraries(test_ehb_eit dvbdab)

# edi_info - Analyze EDI streams and show subchannel info
add_executable(edi_info
    tools/edi_info.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/pf_reassembler.cpp
    src/logging.cpp
)

# edi_extract - Extract audio from EDI streams without FIC
add_executable(edi_extract
    tools/edi_extract.cpp
    src/parsers/udp_extractor.cpp
    src/parsers/pf_reassembler.cpp
    src/logging.cpp
)

# ----------------------------------------------------------------------------
# Fuzz harnesses (fuzz/README.md). With clang and -DDVBDAB_FUZZ=ON they are
# libFuzzer programs; else they get a main() that runs files and simple
# mutations of them, and ctest runs each over its seeds that way.
# ----------------------------------------------------------------------------
# The examples of the README: built with everything else, as a C program and
# a C++ program against the public headers only
add_executable(example_streamer examples/streamer.c)
target_include_directories(example_streamer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_streamer dvbdab)
set_target_properties(example_streamer PROPERTIES LINKER_LANGUAGE CXX C_STANDARD 99 C_EXTENSIONS OFF)
add_executable(example_scanner examples/scanner.cpp)
target_include_directories(example_scanner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_scanner dvbdab)

enable_testing()

foreach(f edi_stream eti_frames pad mot_epg ts_inputs)
    if(DVBDAB_LIBFUZZER)
        add_executable(fuzz_${f} fuzz/fuzz_${f}.cpp)
        target_link_options(fuzz_${f} PRIVATE -fsanitize=fuzzer)
    else()
        add_executable(fuzz_${f} fuzz/fuzz_${f}.cpp fuzz/standalone.cpp)
        add_test(NAME fuzz_${f} COMMAND fuzz_${f} -runs=3000 -seed=1 ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/seeds/${f})
    endif()
    target_link_libraries(fuzz_${f} dvbdab)
endforeach()

# ----------------------------------------------------------------------------
# Tests that check themselves, without a capture: `ctest` runs them (not in
# a fuzzing build: they test that a wrong checksum is refused)
# ----------------------------------------------------------------------------
if(NOT DVBDAB_FUZZ)

foreach(t test_edi_input test_dabplus_decoder test_pad_rds test_ts_output test_data_limits test_ensemble_changes
          test_logos test_no_fic test_scanner_clock)
    add_executable(${t} tests/${t}.cpp)
    target_link_libraries(${t} dvbdab)
    add_test(NAME ${t} COMMAND ${t})
endforeach()
add_test(NAME test_ip_checks COMMAND test_ip_checks)
add_test(NAME test_etina_sync COMMAND test_etina_sync)

# With a capture (not in the repository): -DDVBDAB_TEST_CAPTURE=<an MPE
# capture of an EDI ensemble, PID 3000>; without it the test is skipped
set(DVBDAB_TEST_CAPTURE "" CACHE FILEPATH "MPE capture for test_ipv4_input")
add_test(NAME test_ipv4_input COMMAND test_ipv4_input ${DVBDAB_TEST_CAPTURE})
set_tests_properties(test_ipv4_input PROPERTIES SKIP_RETURN_CODE 77)
endif() # NOT DVBDAB_FUZZ

endif() # CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR

# ============================================================================
# Install targets
# ============================================================================
include(GNUInstallDirs)

# Generate pkg-config file
# The version is the one in the header
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/include/dvbdab/dvbdab_c.h DVBDAB_VERSION_LINES
     REGEX "^#define DVBDAB_VERSION_(MAJOR|MINOR|PATCH) [0-9]+")
string(REGEX REPLACE ".*MAJOR ([0-9]+).*MINOR ([0-9]+).*PATCH ([0-9]+).*" "\\1.\\2.\\3"
       DVBDAB_VERSION "${DVBDAB_VERSION_LINES}")
message(STATUS "libdvbdab ${DVBDAB_VERSION}")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/dvbdab.pc.in
    ${CMAKE_CURRENT_BINARY_DIR}/dvbdab.pc
    @ONLY
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dvbdab.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

install(TARGETS dvbdab
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# Public API headers
install(DIRECTORY include/dvbdab
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# Internal headers needed for full streaming API
install(FILES
    src/ensemble_manager.hpp
    src/dab_parser.h
    src/dab_stream_parser.h
    src/logging.h
    src/etina_pipeline.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dvbdab
)

install(FILES
    src/parsers/udp_extractor.hpp
    src/parsers/pf_reassembler.hpp
    src/parsers/packet_decoder.hpp
    src/parsers/spi_parser.hpp
    src/parsers/spi_si_parser.hpp
    src/parsers/ehb_parser.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dvbdab/parsers
)

install(FILES
    src/output/ts_muxer.hpp
    src/output/ts_tables.hpp
    src/output/dab_stream_processor.hpp
    src/output/logo_store.hpp
    src/output/dabplus_decoder.hpp
    src/output/aac_transcoder.hpp
    src/output/dab_mp2_decoder.hpp
    src/output/pad_decoder.hpp
    src/output/spi_schedule_bridge.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dvbdab/output
)

install(FILES
    src/utils/crc_utils.hpp
    src/utils/rs_dabplus.hpp
    src/utils/byte_utils.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dvbdab/utils
)
