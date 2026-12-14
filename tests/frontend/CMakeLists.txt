add_executable(test_frontend_project_setup test_project_setup.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_setup)
target_link_libraries(test_frontend_project_setup PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_project_setup PRIVATE cxx_std_17)
include(GoogleTest)
add_executable(test_frontend_project_grid test_project_grid.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_grid)
target_link_libraries(test_frontend_project_grid PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_project_grid PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_project_grid PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")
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
# GTest::gtest et non gtest_main : le fichier définit son propre main(), qui crée la QApplication offscreen
# avant les tests et la détruit avant les objets statiques de la plateforme Qt.
target_link_libraries(test_frontend_preview_benchmark PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_preview_benchmark PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_preview_benchmark PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_pipeline_results test_pipeline_results.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_pipeline_results)
target_link_libraries(test_frontend_pipeline_results PRIVATE kikirpa_frontend GTest::gtest_main)
target_compile_features(test_frontend_pipeline_results PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_pipeline_results PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_utils test_frontend_utils.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_utils)
# GTest::gtest et non gtest_main : le fichier définit son propre main(), qui crée la QApplication offscreen
# dont les tests des widgets utilitaires ont besoin.
target_link_libraries(test_frontend_utils PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_utils PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_utils PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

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


add_executable(test_frontend_mainwindow_resume test_mainwindow_resume.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_mainwindow_resume)
target_link_libraries(test_frontend_mainwindow_resume PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_mainwindow_resume PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_mainwindow_resume PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_mainwindow_close test_mainwindow_close.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_mainwindow_close)
target_link_libraries(test_frontend_mainwindow_close PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_mainwindow_close PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_mainwindow_close PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_pipeline_error_alert test_pipeline_error_alert.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_pipeline_error_alert)
target_link_libraries(test_frontend_pipeline_error_alert PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_pipeline_error_alert PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_pipeline_error_alert PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_undo_redo test_undo_redo.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_undo_redo)
target_link_libraries(test_frontend_undo_redo PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_undo_redo PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_undo_redo PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_homepage test_homepage.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_homepage)
target_link_libraries(test_frontend_homepage PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_homepage PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_homepage PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_project_deletion test_project_deletion.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_project_deletion)
# GTest::gtest et non gtest_main : le main du fichier crée la QApplication offscreen (MainWindow, boîtes modales).
target_link_libraries(test_frontend_project_deletion PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_project_deletion PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_project_deletion PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_right_panel test_right_panel.cpp)
kikirpa_copy_onnxruntime_dlls(test_frontend_right_panel)
target_link_libraries(test_frontend_right_panel PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_right_panel PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_right_panel PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

add_executable(test_frontend_user_guide test_user_guide.cpp "${PROJECT_SOURCE_DIR}/resources/resources.qrc")
set_target_properties(test_frontend_user_guide PROPERTIES AUTORCC ON)
kikirpa_copy_onnxruntime_dlls(test_frontend_user_guide)
target_link_libraries(test_frontend_user_guide PRIVATE kikirpa_frontend GTest::gtest)
target_compile_features(test_frontend_user_guide PRIVATE cxx_std_17)
gtest_discover_tests(test_frontend_user_guide PROPERTIES LABELS "unit" ENVIRONMENT "${KIKIRPA_TEST_ENVIRONMENT}")

# Même stockage temporaire pour tous les tests frontend, y compris ceux qui utilisent le main de GoogleTest.
# Une bibliothèque objet garantit l'enregistrement de l'environnement sans le recompiler pour chaque binaire.
# La boucle ci-dessous ne voit que les cibles déjà déclarées : tout nouvel exécutable de test va au-dessus.
add_library(kikirpa_frontend_test_settings OBJECT test_settings.cpp)
target_link_libraries(kikirpa_frontend_test_settings PRIVATE Qt6::Core GTest::gtest)
target_compile_features(kikirpa_frontend_test_settings PRIVATE cxx_std_17)
get_property(frontend_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(frontend_test_target IN LISTS frontend_test_targets)
    get_target_property(frontend_test_target_type ${frontend_test_target} TYPE)
    if(frontend_test_target_type STREQUAL "EXECUTABLE")
        target_sources(${frontend_test_target} PRIVATE $<TARGET_OBJECTS:kikirpa_frontend_test_settings>)
    endif()
endforeach()
