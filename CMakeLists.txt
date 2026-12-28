cmake_minimum_required(VERSION 3.24)
project(ScreenAITranslator VERSION 3.5.0 LANGUAGES CXX RC)
set(SAT_APP_NAME "Define Translate")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Windows x64 is required")
endif()
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
include(cmake/WinUI.cmake)
include(cmake/Ocr.cmake)
if(MSVC)
  add_compile_options(/utf-8 /W4 /permissive- /EHsc)
endif()
add_library(sat_core
 src/app/IdleRestart.cpp
 src/app/SourceMatching.cpp
 src/common/Platform.cpp
 src/common/Diagnostics.cpp
 src/common/I18n.cpp
 src/common/Trace.cpp
 src/capture/Capture.cpp
 src/capture/TextDetection.cpp
 src/capture/BundledOcr.cpp
 src/capture/ImageInput.cpp
 src/providers/Provider.cpp
 src/providers/RequestParameters.cpp
 src/providers/VisionResponse.cpp
 src/providers/TranslationQuality.cpp
 src/providers/Catalog.cpp
 src/settings/Store.cpp)
target_include_directories(sat_core PUBLIC src third_party)
target_compile_definitions(sat_core PRIVATE SAT_VERSION="V${PROJECT_VERSION}")
target_include_directories(sat_core SYSTEM PRIVATE "${SAT_ORT_INCLUDE}")
target_include_directories(sat_core PRIVATE "${CMAKE_BINARY_DIR}/_deps/winui-projection")
target_link_libraries(sat_core PUBLIC windowsapp)
target_link_libraries(sat_core PUBLIC d3d11 dxgi windowscodecs ole32 oleaut32 runtimeobject crypt32 winhttp shcore shell32 advapi32 user32 gdi32)
add_library(sat_ui
 src/app/TranslationPipeline.cpp
 src/selection/Selection.cpp src/overlay/SpatialLayout.cpp
 src/overlay/Overlay.cpp src/overlay/TextRim.cpp src/overlay/TextSelection.cpp src/overlay/OverlayToolbar.cpp src/settings/SettingsWindow.cpp src/settings/WinUIRuntime.cpp
 src/settings/TextTranslationPage.cpp)
target_link_libraries(sat_ui PUBLIC sat_core sat_winui comctl32 d2d1 dwrite dwmapi comdlg32 msimg32 propsys)
target_compile_definitions(sat_ui PRIVATE SAT_APP_ICON_NAME="${SAT_APP_ICON_NAME}")
add_executable(ScreenAITranslator WIN32
 src/app/App.cpp
 resources/app.rc)
set_target_properties(ScreenAITranslator PROPERTIES OUTPUT_NAME "${SAT_APP_NAME}")
target_link_libraries(ScreenAITranslator PRIVATE sat_ui)
target_link_options(ScreenAITranslator PRIVATE /MANIFEST:NO)
sat_deploy_winui(ScreenAITranslator)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CoreTests.cpp")
enable_testing()
option(SAT_INTERACTIVE_TESTS "Enable tests that display desktop windows" OFF)
add_executable(CoreTests tests/CoreTests.cpp tests/CaptureTests.cpp tests/StoreTests.cpp tests/WorkerTests.cpp)
target_link_libraries(CoreTests PRIVATE sat_core)
add_test(NAME CoreTests COMMAND CoreTests)
add_executable(ProviderTests tests/ProviderTests.cpp)
target_link_libraries(ProviderTests PRIVATE sat_core ws2_32)
add_test(NAME ProviderTests COMMAND ProviderTests)
add_test(NAME ContentTranslationTests COMMAND ProviderTests --content-translation)
set_tests_properties(ContentTranslationTests PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
add_executable(DiagnosticsTests tests/DiagnosticsTests.cpp)
target_link_libraries(DiagnosticsTests PRIVATE sat_core)
add_test(NAME DiagnosticsTests COMMAND DiagnosticsTests)
add_executable(SettingsPersistenceTests tests/SettingsPersistenceTests.cpp tests/StoreTests.cpp)
target_link_libraries(SettingsPersistenceTests PRIVATE sat_core)
add_test(NAME SettingsPersistenceTests COMMAND SettingsPersistenceTests)
add_executable(PipelineDiagnosticsTests tests/PipelineDiagnosticsTests.cpp)
target_link_libraries(PipelineDiagnosticsTests PRIVATE sat_ui)
sat_deploy_ocr(PipelineDiagnosticsTests)
add_test(NAME PipelineDiagnosticsTests COMMAND PipelineDiagnosticsTests)
set_tests_properties(PipelineDiagnosticsTests PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
add_executable(LiveApiDiagnostic tests/LiveApiDiagnostic.cpp)
target_link_libraries(LiveApiDiagnostic PRIVATE sat_ui)
add_executable(TranslationBenchmark tests/TranslationBenchmark.cpp)
target_link_libraries(TranslationBenchmark PRIVATE sat_ui)
add_executable(CaptureLiveTests tests/CaptureTests.cpp)
target_compile_definitions(CaptureLiveTests PRIVATE SAT_CAPTURE_TEST_MAIN)
target_link_libraries(CaptureLiveTests PRIVATE sat_core)
add_executable(CapturePixelTests tests/CapturePixelTests.cpp src/selection/Selection.cpp)
target_link_libraries(CapturePixelTests PRIVATE sat_core msimg32 dwmapi)
add_executable(NativeTests tests/NativeTests.cpp resources/app.rc)
target_link_libraries(NativeTests PRIVATE sat_ui)
target_link_options(NativeTests PRIVATE /MANIFEST:NO)
sat_deploy_winui(NativeTests)
if(SAT_INTERACTIVE_TESTS)
 add_test(NAME NativeTests COMMAND NativeTests)
endif()
add_executable(TextLayoutTests tests/TextLayoutTests.cpp)
target_link_libraries(TextLayoutTests PRIVATE sat_ui)
add_test(NAME TextLayoutTests COMMAND TextLayoutTests)
add_executable(TraceTests tests/TraceTests.cpp)
target_link_libraries(TraceTests PRIVATE sat_ui)
sat_deploy_ocr(TraceTests)
add_test(NAME TraceTests COMMAND TraceTests)
set_tests_properties(TraceTests PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
add_executable(BundledOcrTests tests/BundledOcrTests.cpp)
add_executable(MemoryRegression tests/MemoryRegression.cpp)
target_link_libraries(MemoryRegression PRIVATE sat_core psapi)
sat_deploy_ocr(MemoryRegression)
add_test(NAME MemoryRegression COMMAND MemoryRegression "${CMAKE_BINARY_DIR}/test-output/memory-regression.json")
set_tests_properties(MemoryRegression PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
target_link_libraries(BundledOcrTests PRIVATE sat_core)
add_test(NAME BundledOcrTests COMMAND BundledOcrTests)
set_tests_properties(BundledOcrTests TextLayoutTests PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
foreach(with_runtime IN ITEMS OFF ON)
  add_test(NAME MissingOcrRuntime_${with_runtime} COMMAND ${CMAKE_COMMAND}
    "-DTEST_BINARY=$<TARGET_FILE:BundledOcrTests>"
    "-DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/installer-en.png"
    "-DOUTPUT_ROOT=${CMAKE_BINARY_DIR}/test-output"
    "-DOCR_RUNTIME=${SAT_OCR_RUNTIME}/onnxruntime.dll" "-DWITH_RUNTIME=${with_runtime}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/TestMissingOcr.cmake")
  set_tests_properties(MissingOcrRuntime_${with_runtime} PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
endforeach()
add_test(NAME MissingOcrRecognizer COMMAND ${CMAKE_COMMAND}
  "-DTEST_BINARY=$<TARGET_FILE:BundledOcrTests>"
  "-DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/installer-en.png"
  "-DOUTPUT_ROOT=${CMAKE_BINARY_DIR}/test-output"
  "-DOCR_RUNTIME=${SAT_OCR_RUNTIME}/onnxruntime.dll" "-DWITH_RUNTIME=ON" "-DWITH_DETECTOR=ON"
  "-DDETECTOR_MODEL=${SAT_OCR_RUNTIME}/models/det.onnx"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/TestMissingOcr.cmake")
set_tests_properties(MissingOcrRecognizer PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
add_test(NAME MissingKoreanRecognizer COMMAND ${CMAKE_COMMAND}
  "-DTEST_BINARY=$<TARGET_FILE:BundledOcrTests>"
  "-DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/installer-en.png"
  "-DKOREAN_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/upstream/korean-sign.jpg"
  "-DOUTPUT_ROOT=${CMAKE_BINARY_DIR}/test-output"
  "-DOCR_RUNTIME=${SAT_OCR_RUNTIME}/onnxruntime.dll" "-DWITH_RUNTIME=ON" "-DWITH_DETECTOR=ON" "-DWITHOUT_KOREAN=ON"
  "-DDETECTOR_MODEL=${SAT_OCR_RUNTIME}/models/det.onnx" "-DCOMMON_MODEL=${SAT_OCR_RUNTIME}/models/rec-ja.onnx"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/TestMissingOcr.cmake")
set_tests_properties(MissingKoreanRecognizer PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
add_executable(WinUISettingsTests tests/WinUISettingsTests.cpp resources/app.rc)
add_executable(SettingsConfigurationTests tests/SettingsConfigurationTests.cpp resources/app.rc)
target_link_libraries(SettingsConfigurationTests PRIVATE sat_ui psapi)
target_link_options(SettingsConfigurationTests PRIVATE /MANIFEST:NO)
sat_deploy_winui(SettingsConfigurationTests)
add_test(NAME SettingsConfigurationTests COMMAND SettingsConfigurationTests)
set_tests_properties(SettingsConfigurationTests PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
add_executable(TextTranslationUiTests tests/TextTranslationUiTests.cpp resources/app.rc)
target_link_libraries(TextTranslationUiTests PRIVATE sat_ui ws2_32)
target_link_options(TextTranslationUiTests PRIVATE /MANIFEST:NO)
sat_deploy_winui(TextTranslationUiTests)
add_test(NAME TextTranslationUiTests COMMAND TextTranslationUiTests)
set_tests_properties(TextTranslationUiTests PROPERTIES TIMEOUT 50 RUN_SERIAL TRUE)
target_link_libraries(WinUISettingsTests PRIVATE sat_ui)
target_link_options(WinUISettingsTests PRIVATE /MANIFEST:NO)
sat_deploy_winui(WinUISettingsTests)
if(SAT_INTERACTIVE_TESTS)
 add_test(NAME WinUISettingsTests COMMAND WinUISettingsTests)
endif()
add_executable(AppIntegrationTests tests/AppIntegrationTests.cpp resources/app.rc)
add_executable(IdleLifecycleTests tests/IdleLifecycleTests.cpp resources/app.rc)
target_link_libraries(IdleLifecycleTests PRIVATE sat_ui psapi)
target_link_options(IdleLifecycleTests PRIVATE /MANIFEST:NO /MAP)
sat_deploy_winui(IdleLifecycleTests)
sat_deploy_ocr(IdleLifecycleTests)
add_test(NAME IdleLifecycleTests COMMAND IdleLifecycleTests)
set_tests_properties(IdleLifecycleTests PROPERTIES TIMEOUT 50 RUN_SERIAL TRUE)
target_link_libraries(AppIntegrationTests PRIVATE sat_ui psapi)
target_link_options(AppIntegrationTests PRIVATE /MANIFEST:NO)
sat_deploy_winui(AppIntegrationTests)
if(SAT_INTERACTIVE_TESTS)
 add_test(NAME AppIntegrationTests COMMAND AppIntegrationTests)
 set_tests_properties(NativeTests WinUISettingsTests AppIntegrationTests PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
endif()
set_tests_properties(CoreTests ProviderTests PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
endif()
install(TARGETS ScreenAITranslator RUNTIME DESTINATION .)
install(FILES resources/app.ico DESTINATION . RENAME "${SAT_APP_ICON_NAME}")
install(DIRECTORY "${SAT_RUNTIME}/" DESTINATION .)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CoreTests.cpp")
configure_file(tests/fixtures/installer-en.png test-fixtures/installer-en.png COPYONLY)
configure_file(tests/fixtures/news-ja.png test-fixtures/news-ja.png COPYONLY)
configure_file(tests/fixtures/news-ja-translations.json test-fixtures/news-ja-translations.json COPYONLY)
file(COPY tests/fixtures/user DESTINATION "${CMAKE_BINARY_DIR}/test-fixtures")
file(COPY tests/fixtures/upstream DESTINATION "${CMAKE_BINARY_DIR}/test-fixtures")

foreach(target IN ITEMS CoreTests ProviderTests LiveApiDiagnostic TranslationBenchmark CaptureLiveTests CapturePixelTests NativeTests TextLayoutTests BundledOcrTests WinUISettingsTests AppIntegrationTests)
  sat_deploy_ocr(${target})
endforeach()
endif()
sat_deploy_ocr(ScreenAITranslator)
install(DIRECTORY "${SAT_OCR_RUNTIME}/" DESTINATION .)
