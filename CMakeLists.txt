cmake_minimum_required(VERSION 3.15.0)
project(SonoraPlay VERSION 1.3.0 LANGUAGES CXX)

if (NOT WIN32)
    message(FATAL_ERROR "Sonora Play builds on Windows only")
endif()

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if (MSVC)
    # sources (translations) are UTF-8
    add_compile_options(/utf-8)

    # Release: SonoraPlay.pdb as well (kept with each release), so a crash report (.dmp) shows where it happened;
    # /Z7: the debug info in the object files (no PDB shared by the parallel compilers)
    add_compile_options($<$<CONFIG:Release>:/Z7>)
    add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# locate packages
find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Widgets)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets)
find_package(unofficial-wintoast CONFIG REQUIRED)

find_package(OpenSSL REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(sockpp CONFIG REQUIRED)

# Sonora Play library
set(LIBRARY_SOURCES lib/dnssd.cpp lib/RaopServer.cpp lib/LayerCake.cpp lib/base64.cpp
        lib/crypto.cpp lib/HairTunes.cpp lib/AlacDecoder.cpp lib/libutils.cpp lib/RaopEndpoint.cpp
        lib/audio/AudioPlayer.cpp lib/SuspendInhibitor.cpp lib/Networking.cpp
        lib/DmapParser.cpp lib/KeyboardHook.cpp)

# audio output: format conversion, resampler, options (the WASAPI player is lib/audio/AudioPlayer.cpp)
list(APPEND LIBRARY_SOURCES lib/audio/AudioProcessing.cpp lib/audio/Resampler.cpp lib/audio/OutputOptions.cpp)

# optional sound processing: equalizer, crossfeed, leveler
list(APPEND LIBRARY_SOURCES lib/dsp/DspChain.cpp lib/dsp/Equalizer.cpp lib/dsp/Crossfeed.cpp
        lib/dsp/Leveler.cpp lib/dsp/PeakLimiter.cpp)

# AirPlay 2 sources
set(AIRPLAY2_SOURCES lib/airplay2/Ap2Crypto.cpp lib/airplay2/Tlv8.cpp lib/airplay2/Plist.cpp
        lib/airplay2/Srp.cpp lib/airplay2/Pairing.cpp lib/airplay2/SecureChannel.cpp
        lib/airplay2/PtpClock.cpp lib/airplay2/Ap2Decoder.cpp lib/airplay2/Ap2Playback.cpp lib/airplay2/Ap2AudioSession.cpp
        lib/airplay2/AirPlay2Handler.cpp lib/airplay2/FairPlaySetup.cpp)
list(APPEND LIBRARY_SOURCES ${AIRPLAY2_SOURCES})

# FFmpeg (libavcodec, libavutil, libswresample) is needed to decode AirPlay 2 audio (AAC / ALAC)
option(SONORA_WITH_FFMPEG "Enable AirPlay 2 audio decoding with FFmpeg" ON)
set(SONORA_FFMPEG_FOUND OFF)
if (SONORA_WITH_FFMPEG)
    # vcpkg: ffmpeg[avcodec,swresample]
    find_package(FFMPEG)
    if (FFMPEG_FOUND)
        set(SONORA_FFMPEG_FOUND ON)
    endif()
endif()
if (SONORA_FFMPEG_FOUND)
    message(STATUS "FFmpeg found: AirPlay 2 support enabled")
elseif (SONORA_WITH_FFMPEG)
    message(WARNING "FFmpeg not found: AirPlay 2 support will be disabled")
else()
    message(STATUS "SONORA_WITH_FFMPEG is OFF: AirPlay 2 support disabled")
endif()

add_library(SonoraLib STATIC ${LIBRARY_SOURCES})
if (MSVC)
    # dismiss several warnings
    target_compile_options(SonoraLib PRIVATE -wd4996)
endif()
target_include_directories(SonoraLib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/inc")
target_include_directories(SonoraLib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lib/Bonjour")
target_link_libraries(SonoraLib PRIVATE spdlog::spdlog spdlog::spdlog_header_only)
target_link_libraries(SonoraLib PUBLIC OpenSSL::SSL OpenSSL::Crypto)
if (SONORA_FFMPEG_FOUND)
    target_compile_definitions(SonoraLib PRIVATE SONORA_HAS_FFMPEG=1)
    target_include_directories(SonoraLib PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(SonoraLib PUBLIC ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(SonoraLib PUBLIC ${FFMPEG_LIBRARIES})
endif()
target_include_directories(SonoraLib PRIVATE ${SOCKPP_INCLUDE_DIRS})

# Sonora Play application
set(LOCALIZATION_SOURCES    app/localization/LanguageManager.cpp
                            app/localization/StringIDs.cpp
                            app/localization/English.cpp
                            app/localization/Japanese.cpp
                            app/localization/German.cpp
                            app/localization/Spanish.cpp
                            app/localization/Catalan.cpp
                            app/localization/Russian.cpp)

# the look of the app: theme, style, icons and the custom widgets
set(UI_SOURCES  app/ui/Theme.cpp
                app/ui/Style.cpp
                app/ui/Graphics.cpp
                app/ui/Icons.cpp
                app/ui/AppIcon.cpp
                app/ui/Controls.cpp
                app/ui/Grouped.cpp
                app/ui/Record.cpp
                app/ui/TurntableView.cpp
                app/ui/MiniPlayer.cpp
                app/ui/NoticeBar.cpp
                app/ui/UpdateBanner.cpp)

# everything of the app but main(): a library, which the app and the UI tests link
set(APP_SOURCES app/MainDlg.cpp
                app/ConnectionInfo.cpp
                app/DacpService.cpp
                app/TimeLabel.cpp
                app/AppSettings.cpp
                app/SoundSettings.cpp
                app/SettingsDlg.cpp
                app/BugReportDlg.cpp
                app/CrashHandler.cpp
                app/Diagnostics.cpp
                app/InstanceGuard.cpp
                app/NetworkCheck.cpp
                app/UiPreview.cpp
                app/UpdateChecker.cpp
                app/Updater.cpp
                app/WindowsMultimediaStateReceiver.cpp
                ${UI_SOURCES}
                ${LOCALIZATION_SOURCES})

add_library(SonoraApp STATIC ${APP_SOURCES})

if (MSVC)
    # C++/WinRT must use standard coroutines (C++20) to match the coroutine ABI of the Qt libraries
    set_property(TARGET SonoraApp PROPERTY CXX_STANDARD 20)
    # dismiss several warnings
    target_compile_definitions(SonoraApp PUBLIC _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS=1)
    target_compile_options(SonoraApp PRIVATE -wd4996)
endif()
# the app's own headers ("ui/Theme.h", ...)
target_include_directories(SonoraApp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/app")
# the app's version (About page, update check, .rc version info)
target_compile_definitions(SonoraApp PUBLIC SONORA_VERSION="${PROJECT_VERSION}"
    SONORA_VERSION_MAJOR=${PROJECT_VERSION_MAJOR} SONORA_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    SONORA_VERSION_PATCH=${PROJECT_VERSION_PATCH})
target_link_libraries(SonoraApp PUBLIC SonoraLib)
target_link_libraries(SonoraApp PUBLIC OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(SonoraApp PUBLIC spdlog::spdlog spdlog::spdlog_header_only)
target_link_libraries(SonoraApp PUBLIC Sockpp::sockpp-static)
target_link_libraries(SonoraApp PUBLIC Qt${QT_VERSION_MAJOR}::Widgets)
target_link_libraries(SonoraApp PUBLIC unofficial::wintoast::wintoast)
target_link_libraries(SonoraApp PUBLIC windowsapp winhttp dwmapi iphlpapi ole32 oleaut32 dbghelp)

# the Windows resource file (icon, version info); the look is drawn in code (app/ui)
set(APP_RESOURCE app/SonoraPlay.rc)

add_executable(SonoraPlay app/main.cpp ${APP_RESOURCE})

if (MSVC)
    message(STATUS "Build-Type: ${CMAKE_BUILD_TYPE} in folder: ${CMAKE_CURRENT_SOURCE_DIR}")
    if (CMAKE_BUILD_TYPE MATCHES ".*Rel.*")
        message(STATUS "We'll create a Windows-App")
        # this magic setting makes our app native to Windows (just for Release builds)
        # otherwise we'll create a "console" app
        set_target_properties(SonoraPlay PROPERTIES WIN32_EXECUTABLE ON)
    else()
        message(STATUS "We'll create a Console-App")
    endif()
    set_property(TARGET SonoraPlay PROPERTY CXX_STANDARD 20)
    target_compile_options(SonoraPlay PRIVATE -wd4996)
endif()
target_link_libraries(SonoraPlay PRIVATE SonoraApp Qt${QT_VERSION_MAJOR}::Widgets)

# Unit testing (BUILD_TESTING comes from CTest, ON by default; -DBUILD_TESTING=OFF skips the tests)
include(CTest)
if (BUILD_TESTING)
    find_package(GTest CONFIG REQUIRED)
    enable_testing()

    set(TEST_SOURCES    test/main.cpp
                        test/StreamTest.cpp
                        test/EndpointTest.cpp
                        test/TrimTest.cpp
                        test/QueueTest.cpp
                        test/NetworkingTest.cpp
                        test/ValueTest.cpp
                        test/AirPlay2Test.cpp
                        test/AlacDecoderTest.cpp
                        test/NetworkHardeningTest.cpp
                        test/PcmToolsTest.cpp
                        test/DspTest.cpp
                        test/AudioOutputTest.cpp
                        test/PauseResumeTest.cpp)

    add_executable(SonoraPlayTest ${TEST_SOURCES})

    if (MSVC)
        # dismiss several warnings
        target_compile_options(SonoraPlayTest PRIVATE -wd4996)
    endif()
    target_link_libraries(SonoraPlayTest PRIVATE GTest::gtest GTest::gtest_main GTest::gmock GTest::gmock_main)
    target_link_libraries(SonoraPlayTest PRIVATE SonoraLib)
    target_link_libraries(SonoraPlayTest PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_link_libraries(SonoraPlayTest PRIVATE Sockpp::sockpp-static)
    target_link_libraries(SonoraPlayTest PRIVATE spdlog::spdlog spdlog::spdlog_header_only)
    if (SONORA_FFMPEG_FOUND)
        # the ALAC tests encode their test streams with FFmpeg
        target_compile_definitions(SonoraPlayTest PRIVATE SONORA_HAS_FFMPEG=1)
        target_include_directories(SonoraPlayTest PRIVATE ${FFMPEG_INCLUDE_DIRS})
    endif()
    add_test(AllTests SonoraPlayTest)

    # the UI: settings, main window, mini player, theme, texts (with a QApplication, windows off screen)
    set(UI_TEST_SOURCES test/ui/UiTestMain.cpp
                        test/ui/UiTestSupport.cpp
                        test/ui/LocalizationTest.cpp
                        test/ui/ConnectionInfoTest.cpp
                        test/ui/VolumeTest.cpp
                        test/ui/MiniPlayerPolicyTest.cpp
                        test/ui/ThemeTest.cpp
                        test/ui/AppIconTest.cpp
                        test/ui/ControlsTest.cpp
                        test/ui/SettingsDlgTest.cpp
                        test/ui/SoundSettingsTest.cpp
                        test/ui/TurntableViewTest.cpp
                        test/ui/MiniPlayerTest.cpp
                        test/ui/TimeLabelTest.cpp
                        test/ui/AppSettingsTest.cpp
                        test/ui/UpdateBannerTest.cpp
                        test/ui/BugReportTest.cpp
                        test/ui/DiagnosticsTest.cpp
                        test/ui/InstanceGuardTest.cpp
                        test/ui/NetworkCheckTest.cpp
                        test/ui/NoticeBarTest.cpp)

    add_executable(SonoraPlayUiTest ${UI_TEST_SOURCES})
    set_property(TARGET SonoraPlayUiTest PROPERTY CXX_STANDARD 20)
    if (MSVC)
        target_compile_options(SonoraPlayUiTest PRIVATE -wd4996)
    endif()
    target_include_directories(SonoraPlayUiTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test/ui")
    target_link_libraries(SonoraPlayUiTest PRIVATE SonoraApp Qt${QT_VERSION_MAJOR}::Widgets GTest::gtest)
    add_test(UiTests SonoraPlayUiTest)
endif()

set(CPACK_PROJECT_NAME ${PROJECT_NAME})
set(CPACK_PROJECT_VERSION ${PROJECT_VERSION})
include(CPack)

if (QT_VERSION_MAJOR EQUAL 6)
    qt_finalize_executable(SonoraPlay)
endif()