find_package(OpenCV 4 REQUIRED COMPONENTS core)
find_package(Eigen3 CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_executable(dependency_smoke dependency_smoke.cpp)
set_target_properties(dependency_smoke PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(dependency_smoke PRIVATE
    opencv_core Eigen3::Eigen GTest::gtest_main spdlog::spdlog
)

include(GoogleTest)
add_executable(recovery_tests operation_test_main.cpp recovery_tests.cpp)
set_target_properties(recovery_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(recovery_tests PRIVATE cadcontour_application GTest::gtest)
target_compile_options(recovery_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
add_executable(recovery_crash_probe recovery_crash_probe.cpp)
set_target_properties(recovery_crash_probe PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(recovery_crash_probe PRIVATE cadcontour_application)
target_compile_options(recovery_crash_probe PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(recovery_tests PRIVATE RECOVERY_CRASH_PROBE_EXE="$<TARGET_FILE:recovery_crash_probe>")
add_dependencies(recovery_tests recovery_crash_probe)
gtest_discover_tests(recovery_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX RecoveryApplication.
    PROPERTIES LABELS production TIMEOUT 45)

add_executable(open_tests operation_test_main.cpp open_tests.cpp)
set_target_properties(open_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(open_tests PRIVATE cadcontour_application GTest::gtest Advapi32)
target_compile_options(open_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(open_tests PRIVATE OPEN_TEST_WORKSPACE="${CMAKE_BINARY_DIR}")
gtest_discover_tests(open_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX OpenApplication.
    PROPERTIES LABELS production TIMEOUT 40)

add_executable(save_tests operation_test_main.cpp save_tests.cpp)
set_target_properties(save_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(save_tests PRIVATE cadcontour_application GTest::gtest)
target_compile_options(save_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
add_executable(save_crash_probe save_crash_probe.cpp)
set_target_properties(save_crash_probe PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(save_crash_probe PRIVATE cadcontour_application)
target_compile_options(save_crash_probe PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(save_tests PRIVATE SAVE_CRASH_PROBE_EXE="$<TARGET_FILE:save_crash_probe>"
    SAVE_TEST_WORKSPACE="${CMAKE_BINARY_DIR}")
add_dependencies(save_tests save_crash_probe)
gtest_discover_tests(save_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX SaveApplication.
    PROPERTIES LABELS production TIMEOUT 90)

add_executable(persistence_tests persistence_tests.cpp project_open_v2_tests.cpp save_transaction_v2_tests.cpp recovery_v3_tests.cpp)
set_target_properties(persistence_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(persistence_tests PRIVATE cadcontour_persistence cadcontour_io GTest::gtest_main)
target_compile_options(persistence_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
add_executable(save_v2_crash_probe save_v2_crash_probe.cpp)
set_target_properties(save_v2_crash_probe PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(save_v2_crash_probe PRIVATE cadcontour_persistence)
target_compile_options(save_v2_crash_probe PRIVATE /W4 /permissive- /fp:precise /utf-8)
add_executable(recovery_v3_crash_probe recovery_v3_crash_probe.cpp)
set_target_properties(recovery_v3_crash_probe PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(recovery_v3_crash_probe PRIVATE cadcontour_persistence)
target_compile_options(recovery_v3_crash_probe PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(persistence_tests PRIVATE OPEN_V2_TEST_WORKSPACE="${CMAKE_BINARY_DIR}"
    SAVE_V2_CRASH_PROBE_EXE="$<TARGET_FILE:save_v2_crash_probe>"
    RECOVERY_V3_CRASH_PROBE_EXE="$<TARGET_FILE:recovery_v3_crash_probe>")
add_dependencies(persistence_tests save_v2_crash_probe recovery_v3_crash_probe)
foreach(manifest_test_target IN ITEMS persistence_tests open_tests recovery_tests)
    target_compile_definitions(${manifest_test_target} PRIVATE
        MANIFEST_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/persistence")
endforeach()
gtest_discover_tests(persistence_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX Persistence.
    PROPERTIES LABELS production TIMEOUT 30)

add_executable(asc_xyz_tests asc_xyz_parser_tests.cpp asc_xyz_importer_tests.cpp)
set_target_properties(asc_xyz_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(asc_xyz_tests PRIVATE cadcontour_io GTest::gtest_main)
target_compile_options(asc_xyz_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(asc_xyz_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX AscXyz.
    PROPERTIES LABELS production TIMEOUT 30)

gtest_discover_tests(dependency_smoke DISCOVERY_MODE PRE_TEST PROPERTIES LABELS production)

add_executable(cache_tests cache_codec_tests.cpp cache_format_tests.cpp cache_file_tests.cpp cache_stream_sort_tests.cpp
    cache_writer_tests.cpp cache_reader_tests.cpp cache_reliability_tests.cpp)
set_target_properties(cache_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(cache_tests PRIVATE cadcontour_cache GTest::gtest_main)
target_compile_options(cache_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
add_executable(cache_crash_probe cache_crash_probe.cpp)
set_target_properties(cache_crash_probe PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(cache_crash_probe PRIVATE cadcontour_cache)
target_compile_options(cache_crash_probe PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(cache_tests PRIVATE CACHE_CRASH_PROBE_EXE="$<TARGET_FILE:cache_crash_probe>")
add_dependencies(cache_tests cache_crash_probe)
gtest_discover_tests(cache_tests DISCOVERY_MODE PRE_TEST TEST_FILTER "-CacheReaderIntegration.*"
    PROPERTIES LABELS production TIMEOUT 30)
add_test(NAME cache_reader_integration COMMAND cache_tests --gtest_filter=CacheReaderIntegration.*)
set_tests_properties(cache_reader_integration PROPERTIES LABELS cache_integration TIMEOUT 300)

add_executable(project_tests project_tests.cpp coordinate_tests.cpp)
set_target_properties(project_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(project_tests PRIVATE cadcontour_application GTest::gtest_main)
target_compile_options(project_tests PRIVATE /W4 /permissive- /fp:precise)
gtest_discover_tests(project_tests DISCOVERY_MODE PRE_TEST PROPERTIES LABELS production)

add_executable(raster_grid_tests raster_grid_tests.cpp)
set_target_properties(raster_grid_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(raster_grid_tests PRIVATE cadcontour_core GTest::gtest_main)
target_compile_options(raster_grid_tests PRIVATE /W4 /permissive- /fp:precise)
gtest_discover_tests(raster_grid_tests DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS production TIMEOUT 30)

add_executable(density_tile_store_tests density_tile_store_tests.cpp)
set_target_properties(density_tile_store_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(density_tile_store_tests PRIVATE cadcontour_density GTest::gtest_main ZLIB::ZLIB)
target_compile_options(density_tile_store_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(density_tile_store_tests DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS production TIMEOUT 30)

add_executable(density_build_tests density_build_tests.cpp)
set_target_properties(density_build_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(density_build_tests PRIVATE cadcontour_density GTest::gtest_main)
target_compile_options(density_build_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(density_build_tests DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS production TIMEOUT 30)

add_executable(density_build_benchmark EXCLUDE_FROM_ALL density_build_benchmark.cpp)
set_target_properties(density_build_benchmark PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(density_build_benchmark PRIVATE cadcontour_density cadcontour_persistence)
target_compile_options(density_build_benchmark PRIVATE /W4 /permissive- /fp:precise /utf-8)

add_executable(density_tile_benchmark EXCLUDE_FROM_ALL density_tile_benchmark.cpp)
set_target_properties(density_tile_benchmark PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(density_tile_benchmark PRIVATE cadcontour_density)
target_compile_options(density_tile_benchmark PRIVATE /W4 /permissive- /fp:precise /utf-8)

add_executable(operation_tests operation_test_main.cpp operation_tests.cpp density_build_operation_tests.cpp)
set_target_properties(operation_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(operation_tests PRIVATE cadcontour_application GTest::gtest)
target_compile_options(operation_tests PRIVATE /W4 /permissive- /utf-8)
gtest_discover_tests(operation_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 30 LABELS production)

add_executable(density_controller_tests operation_test_main.cpp density_controller_binding_tests.cpp
    density_controller_lifecycle_tests.cpp density_controller_selection_tests.cpp density_persistence_workflow_tests.cpp)
set_target_properties(density_controller_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(density_controller_tests PRIVATE cadcontour_application GTest::gtest)
target_compile_options(density_controller_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(density_controller_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 30 LABELS production)

add_executable(import_application_tests operation_test_main.cpp import_application_tests.cpp)
set_target_properties(import_application_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(import_application_tests PRIVATE cadcontour_application cadcontour_persistence GTest::gtest)
target_compile_options(import_application_tests PRIVATE /W4 /permissive- /utf-8)
gtest_discover_tests(import_application_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX AscApplication.
    PROPERTIES TIMEOUT 30 LABELS production)

add_executable(nonzero_z_confirmation_tests operation_test_main.cpp nonzero_z_confirmation_tests.cpp)
set_target_properties(nonzero_z_confirmation_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(nonzero_z_confirmation_tests PRIVATE cadcontour_application GTest::gtest)
target_compile_options(nonzero_z_confirmation_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(nonzero_z_confirmation_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX AscConfirmation.
    PROPERTIES TIMEOUT 30 LABELS production)

add_executable(view_model_tests view_model_tests.cpp)
set_target_properties(view_model_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
target_link_libraries(view_model_tests PRIVATE cadcontour_ui cadcontour_uiplugin GTest::gtest_main)
target_compile_options(view_model_tests PRIVATE /W4 /permissive- /utf-8)
gtest_discover_tests(view_model_tests DISCOVERY_MODE PRE_TEST PROPERTIES LABELS production)

qt_add_executable(qml_integration_tests qml_test_main.cpp qml_integration_tests.cpp)
target_link_libraries(qml_integration_tests PRIVATE
    cadcontour_ui cadcontour_uiplugin Qt6::Quick GTest::gtest)
target_compile_options(qml_integration_tests PRIVATE /W4 /permissive- /utf-8)
gtest_discover_tests(qml_integration_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 30 LABELS production)

qt_add_executable(gui_import_tests qml_test_main.cpp gui_import_tests.cpp gui_lifecycle_tests.cpp)
target_link_libraries(gui_import_tests PRIVATE
    cadcontour_ui cadcontour_uiplugin Qt6::Quick GTest::gtest)
target_compile_options(gui_import_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(gui_import_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX AscGui.
    PROPERTIES TIMEOUT 30 LABELS production)

qt_add_executable(gui_file_tests qml_test_main.cpp gui_file_tests.cpp)
target_link_libraries(gui_file_tests PRIVATE cadcontour_ui cadcontour_uiplugin Qt6::Quick GTest::gtest)
target_compile_options(gui_file_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
gtest_discover_tests(gui_file_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX FileGui.
    PROPERTIES TIMEOUT 30 LABELS production)

qt_add_executable(gui_recovery_tests qml_test_main.cpp gui_recovery_tests.cpp)
target_link_libraries(gui_recovery_tests PRIVATE cadcontour_ui cadcontour_uiplugin Qt6::Quick GTest::gtest)
target_compile_options(gui_recovery_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
target_compile_definitions(gui_recovery_tests PRIVATE RECOVERY_CRASH_PROBE_EXE="$<TARGET_FILE:recovery_crash_probe>")
add_dependencies(gui_recovery_tests recovery_crash_probe)
gtest_discover_tests(gui_recovery_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX RecoveryGui.
    PROPERTIES TIMEOUT 45 LABELS production)

set_source_files_properties(ProbeWindow.qml PROPERTIES QT_RESOURCE_ALIAS ProbeWindow.qml)
qt_add_qml_module(cadcontour_verification STATIC
    URI CADContour2D.Verification VERSION 1.0
    OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/CADContour2D/Verification"
    QML_FILES ProbeWindow.qml
    SOURCES operation_probe.h operation_probe.cpp
    IMPORTS CADContour2D
)
target_link_libraries(cadcontour_verification PUBLIC cadcontour_ui cadcontour_uiplugin Qt6::Quick)
target_compile_options(cadcontour_verification PRIVATE /W4 /permissive- /utf-8)
qt_add_executable(operation_probe operation_probe_main.cpp)
target_link_libraries(operation_probe PRIVATE cadcontour_verification cadcontour_verificationplugin)
target_compile_options(operation_probe PRIVATE /W4 /permissive- /utf-8)

if(CADCONTOUR2D_BUILD_TOOLS)
    add_executable(density_benchmark_tests density_benchmark_tests.cpp)
    set_target_properties(density_benchmark_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    target_link_libraries(density_benchmark_tests PRIVATE density_experiment GTest::gtest_main)
    target_compile_options(density_benchmark_tests PRIVATE /W4 /permissive- /fp:precise /utf-8)
    target_compile_definitions(density_benchmark_tests PRIVATE DENSITY_BENCHMARK_EXE="$<TARGET_FILE:density_benchmark>")
    add_dependencies(density_benchmark_tests density_benchmark)
    gtest_discover_tests(density_benchmark_tests DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS density_experiment TIMEOUT 60)

    add_executable(cache_benchmark_tests cache_benchmark_tests.cpp)
    set_target_properties(cache_benchmark_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    target_link_libraries(cache_benchmark_tests PRIVATE Qt6::Core GTest::gtest_main)
    target_compile_options(cache_benchmark_tests PRIVATE /W4 /permissive- /utf-8)
    target_compile_definitions(cache_benchmark_tests PRIVATE
        CACHE_BENCHMARK_EXE="$<TARGET_FILE:cache_benchmark>"
        CACHE_BENCHMARK_REFERENCE="${PROJECT_SOURCE_DIR}/docs/benchmarks/cache05/multi-8m-42m.json")
    add_dependencies(cache_benchmark_tests cache_benchmark)
    gtest_discover_tests(cache_benchmark_tests DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS cache_benchmark TIMEOUT 30)

    add_executable(synthetic_generator_tests synthetic_generator_tests.cpp)
    set_target_properties(synthetic_generator_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    target_link_libraries(synthetic_generator_tests PRIVATE synthetic_generator GTest::gtest_main)
    target_compile_definitions(synthetic_generator_tests PRIVATE
        SYNTHETIC_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/synthetic"
        SYNTHETIC_GENERATOR_EXE="$<TARGET_FILE:synthetic-cloud-generator>"
    )
    add_dependencies(synthetic_generator_tests synthetic-cloud-generator)
    gtest_discover_tests(synthetic_generator_tests DISCOVERY_MODE PRE_TEST)
endif()
