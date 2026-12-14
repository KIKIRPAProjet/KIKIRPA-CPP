add_executable(test_lightglue_step test_lightglue_step.cpp)
target_link_libraries(test_lightglue_step PRIVATE kikirpa_backend GTest::gtest_main)
kikirpa_copy_onnxruntime_dlls(test_lightglue_step)
include(GoogleTest)
gtest_discover_tests(test_lightglue_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

# Test avec un vrai modèle. Par défaut, il est téléchargé pendant la configuration ;
# -DLIGHTGLUE_TEST_MODEL=<chemin> permet d'en utiliser un déjà présent.
set(LIGHTGLUE_TEST_MODEL "" CACHE FILEPATH "Modèle ONNX pour le test d'inférence LightGlue (téléchargé si vide)")
if(LIGHTGLUE_TEST_MODEL)
    if(NOT EXISTS "${LIGHTGLUE_TEST_MODEL}")
        message(FATAL_ERROR "LIGHTGLUE_TEST_MODEL does not exist: ${LIGHTGLUE_TEST_MODEL}")
    endif()
    set(lightglue_test_model "${LIGHTGLUE_TEST_MODEL}")
else()
    set(lightglue_test_model "${CMAKE_BINARY_DIR}/models/raco_aliked_lightglue_pipeline_k1024.onnx")
    file(DOWNLOAD
        https://github.com/fabio-sim/LightGlue-ONNX/releases/download/v3.0/raco_aliked_lightglue_pipeline_k1024.onnx
        "${lightglue_test_model}"
        EXPECTED_HASH SHA256=575e1746138204e19027cb37541cd840c7fc9f2c932b844e9685354a3913bda1
    )
endif()

add_executable(test_lightglue_model test_lightglue_model.cpp)
target_link_libraries(test_lightglue_model PRIVATE kikirpa_backend)
kikirpa_copy_onnxruntime_dlls(test_lightglue_model)
add_test(NAME lightglue_model COMMAND test_lightglue_model "${lightglue_test_model}")
set_tests_properties(lightglue_model PROPERTIES LABELS "integration" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_import_step test_import_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_import_step)
target_link_libraries(test_import_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_import_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_absolute_pos_step test_absolute_pos_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_absolute_pos_step)
target_link_libraries(test_absolute_pos_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_absolute_pos_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_sift_step test_sift_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_sift_step)
target_link_libraries(test_sift_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_sift_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

# Recouvrements horizontal et vertical, marge du rail et recalage du recouvrement (phase-correlation,
# overlap-estimation, sift)
add_executable(test_overlap_calibration test_overlap_calibration.cpp)
kikirpa_copy_onnxruntime_dlls(test_overlap_calibration)
target_link_libraries(test_overlap_calibration PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_overlap_calibration PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_overlap_estimation_step test_overlap_estimation_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_overlap_estimation_step)
target_link_libraries(test_overlap_estimation_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_overlap_estimation_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_final_verification_step test_final_verification_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_final_verification_step)
target_link_libraries(test_final_verification_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_final_verification_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

# Audit qualité de la mosaïque (couverture, positionnement, coutures, saturation)
add_executable(test_quality_metrics test_quality_metrics.cpp)
kikirpa_copy_onnxruntime_dlls(test_quality_metrics)
target_link_libraries(test_quality_metrics PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_quality_metrics PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_vote_2d_step test_vote_2d_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_vote_2d_step)
target_link_libraries(test_vote_2d_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_vote_2d_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_manual_matches_step test_manual_matches_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_manual_matches_step)
target_link_libraries(test_manual_matches_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_manual_matches_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_fusion_step test_fusion_step.cpp)
kikirpa_copy_onnxruntime_dlls(test_fusion_step)
target_link_libraries(test_fusion_step PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_fusion_step PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_fusion_regressions test_fusion_regressions.cpp)
kikirpa_copy_onnxruntime_dlls(test_fusion_regressions)
target_link_libraries(test_fusion_regressions PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_fusion_regressions PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_fusion_benchmark test_fusion_benchmark.cpp)
kikirpa_copy_onnxruntime_dlls(test_fusion_benchmark)
target_link_libraries(test_fusion_benchmark PRIVATE kikirpa_backend GTest::gtest_main)
gtest_discover_tests(test_fusion_benchmark PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")
