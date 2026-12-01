add_executable(test_frontend_project_setup test_project_setup.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_setup)
target_link_libraries(test_frontend_project_setup PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_project_setup PRIVATE cxx_std_17)
include(GoogleTest)
add_executable(test_frontend_project_serializer test_project_serializer.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_serializer)
target_link_libraries(test_frontend_project_serializer PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_project_serializer PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_project_serializer PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")
gtest_discover_tests(test_frontend_project_setup PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_pipeline_worker test_pipeline_worker.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_pipeline_worker)
target_link_libraries(test_frontend_pipeline_worker PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_pipeline_worker PRIVATE cxx_std_17)
# Une seule variable par ENVIRONMENT : dans les PROPERTIES de gtest_discover_tests, une liste « a;b » n'est pas
# transmise de la même façon selon la version de CMake. QT_QPA_PLATFORM=offscreen est posé par le main du test
# (qputenv), avant la création de la QApplication.
gtest_discover_tests(test_frontend_pipeline_worker PROPERTIES LABELS "integration" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_preview_benchmark test_preview_benchmark.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_preview_benchmark)
target_link_libraries(test_frontend_preview_benchmark PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_preview_benchmark PRIVATE cxx_std_17)
# Pas de QT_QPA_PLATFORM : ce test ne crée aucune application Qt (QImage seulement).
gtest_discover_tests(test_frontend_preview_benchmark PROPERTIES ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_pipeline_results test_pipeline_results.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_pipeline_results)
target_link_libraries(test_frontend_pipeline_results PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_pipeline_results PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_pipeline_results PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_image_conversion test_image_conversion.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_image_conversion)
target_link_libraries(test_frontend_image_conversion PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_image_conversion PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_image_conversion PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_project_cache test_project_cache.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_cache)
target_link_libraries(test_frontend_project_cache PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_project_cache PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_project_cache PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")
