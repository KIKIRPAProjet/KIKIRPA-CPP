// src/backend/algorithms/stitching/lightglue/lightglue_matcher.cpp
#include "algorithms/stitching/lightglue/lightglue_matcher.h"

#include "algorithms/stitching/match_refinement.h"
#include "algorithms/stitching/robust_normalization.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/io/unicode_path.h"

#include <nlohmann/json.hpp>   // IWYU pragma: keep (méthodes .value(), .is_null(), Json::object())
#include <onnxruntime_c_api.h>
#include <onnxruntime_cxx_api.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/dnn/dnn.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>     // Pour la gestion dynamique du nombre de cœurs disponibles
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#if defined(__APPLE__) && __has_include(<coreml_provider_factory.h>)
#include <coreml_provider_factory.h>
#define STITCHING_HAS_COREML_PROVIDER 1
#endif

#ifndef STITCHING_PROJECT_ROOT
#define STITCHING_PROJECT_ROOT "."
#endif

namespace LightGlueNs {

    namespace {

        // Seuil par défaut ; réglable via le paramètre JSON "min_confidence".
        constexpr float DEFAULT_MINIMUM_CONFIDENCE_SCORE = 0.6f;

        // RACO/ALIKED+LightGlue exige des dimensions multiples de 32, même sans réduction. Cette contrainte reste
        // valide pour SuperPoint/DISK.
        constexpr int MAXIMUM_EDGE = 3200;
        constexpr int SIZE_MULTIPLE = 32;

        // Au-delà, les threads passent plus de temps à se synchroniser qu'à calculer.
        constexpr unsigned int MAXIMUM_THREAD_COUNT = 16U;

        constexpr double MAXIMUM_VALUE_8_BITS = 255.0;
        constexpr std::size_t COORDINATES_PER_POINT = 2;

        // Modèles batchés (v2.0 SuperPoint/DISK, v3.0 RACO/ALIKED) : une entrée batch, trois sorties.
        constexpr std::size_t BATCH_OUTPUT_COUNT = 3;
        constexpr std::size_t VALUES_PER_BATCH_MATCH = 3;

        // Modèles à deux entrées (v0.x SuperPoint/DISK) : deux entrées, six sorties, dans cet ordre.
        //  - matches0 : à l'index i, l'index du point de l'image B apparié au point i de l'image A, ou -1 ;
        //  - mscores0 : le score de chaque élément de matches0 ;
        //  - kpts0, kpts1 : les coordonnées de tous les points détectés, à plat (x0, y0, x1, y1...).
        // matches1 et mscores1 décrivent les mêmes paires depuis l'image B : seul leur type est vérifié.
        constexpr std::size_t MATCHES0 = 0;
        constexpr std::size_t MATCHES1 = 1;
        constexpr std::size_t MSCORES0 = 2;
        constexpr std::size_t MSCORES1 = 3;
        constexpr std::size_t KPTS0 = 4;
        constexpr std::size_t KPTS1 = 5;
        constexpr std::size_t PAIR_OUTPUT_COUNT = 6;

        // Une bande prête pour le modèle et les échelles qui permettent de revenir à ses coordonnées d'origine.
        struct PreparedImage {
            cv::Mat blob;
            float scaleX = 1.0f;
            float scaleY = 1.0f;
            cv::Size originalSize;
        };

        cv::Size computeModelSize(const cv::Mat& image) {
            const float reduction = std::min(
                1.0f, static_cast<float>(MAXIMUM_EDGE) / static_cast<float>(std::max(image.cols, image.rows)));
            const auto roundToMultiple = [reduction](int length) {
                const float scaledLength = static_cast<float>(length) * reduction / static_cast<float>(SIZE_MULTIPLE);
                return std::max(SIZE_MULTIPLE, static_cast<int>(std::round(scaledLength)) * SIZE_MULTIPLE);
            };
            return {roundToMultiple(image.cols), roundToMultiple(image.rows)};
        }

        // Le modèle attend une image avec 1 canal (ex : SuperPoint) ou 3 canaux (ex : DISK, ALIKED).
        cv::Mat convertChannels(const cv::Mat& image, bool isGreyscale) {
            cv::Mat converted = image;
            if (isGreyscale && image.channels() == 3) {
                cv::cvtColor(image, converted, cv::COLOR_RGB2GRAY);
            } else if (isGreyscale && image.channels() == 4) {
                cv::cvtColor(image, converted, cv::COLOR_RGBA2GRAY);
            } else if (!isGreyscale && image.channels() == 1) {
                cv::cvtColor(image, converted, cv::COLOR_GRAY2RGB);
            } else if (!isGreyscale && image.channels() == 4) {
                cv::cvtColor(image, converted, cv::COLOR_RGBA2RGB);
            }
            return converted;
        }

        void checkInputImage(const cv::Mat& image) {
            if (image.empty()) {
                throw std::runtime_error("LightGlue: image must not be empty");
            }
            if (image.dims != 2 || (image.depth() != CV_8U && image.depth() != CV_16U) ||
                (image.channels() != 1 && image.channels() != 3 && image.channels() != 4)) {
                throw std::invalid_argument("LightGlue: expected a 2D 8/16-bit image with 1, 3 or 4 channels");
            }
        }

        // Prépare une image au format attendu par le modèle ONNX.
        PreparedImage preprocessImage(const cv::Mat& image, bool isGreyscale) {
            checkInputImage(image);

            const cv::Size modelSize = computeModelSize(image);
            cv::Mat resizedImage = image;
            if (modelSize != image.size()) {
                cv::resize(image, resizedImage, modelSize, 0.0, 0.0, cv::INTER_AREA);
            }

            // Normalisation robuste par percentiles [0,5 % ; 99,5 %] hors fond noir (partagée avec SIFT),
            // puis conversion en float [0, 1] et passage au format NCHW.
            const cv::Mat artworkMask = DataNs::computeArtworkMask(resizedImage);
            const cv::Mat normalizedImage = StitchingNs::robustTo8Bit(
                convertChannels(resizedImage, isGreyscale), artworkMask);
            cv::Mat finalImage;
            normalizedImage.convertTo(finalImage, CV_32F, 1.0 / MAXIMUM_VALUE_8_BITS);

            PreparedImage prepared;
            // swapRB = false : convertChannels rend déjà du RGB, l'ordre que le modèle attend. Échanger ici
            // redonnerait du BGR — sans effet aujourd'hui, où le modèle est en niveaux de gris (le blob n'a
            // qu'un canal, et swapRB ne s'applique qu'à trois ou quatre), mais faux dès qu'un modèle couleur
            // sera employé. Les pixels viennent de IONs::readTileLevel, donc en RGB depuis le 24/11/2026.
            prepared.blob = cv::dnn::blobFromImage(finalImage, 1.0, cv::Size(), cv::Scalar(), false, false);
            prepared.scaleX = static_cast<float>(modelSize.width) / static_cast<float>(image.cols);
            prepared.scaleY = static_cast<float>(modelSize.height) / static_cast<float>(image.rows);
            prepared.originalSize = image.size();
            return prepared;
        }

        // Si la dimension des canaux (index 1) est 1, le modèle attend du niveaux de gris (ex : SuperPoint).
        bool modelExpectsGreyscale(const Ort::Session& session) {
            const Ort::TypeInfo typeInfo = session.GetInputTypeInfo(0);
            const std::vector<int64_t> inputDimensions = typeInfo.GetTensorTypeAndShapeInfo().GetShape();
            return inputDimensions.size() >= 2 && inputDimensions[1] == 1;
        }

        struct MatchExtractionContext {
            PreparedImage imageA;
            PreparedImage imageB;
            float minConfidence = DEFAULT_MINIMUM_CONFIDENCE_SCORE;
        };

        std::filesystem::path executableDirectory() {
#if defined(_WIN32)
            constexpr DWORD MAX_EXTENDED_PATH = 32768;
            std::vector<wchar_t> buffer(MAX_EXTENDED_PATH, L'\0');
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (length == 0 || length >= buffer.size()) return {};
            return std::filesystem::path(buffer.data()).parent_path();
#elif defined(__APPLE__)
            uint32_t size = 0;
            _NSGetExecutablePath(nullptr, &size);
            std::vector<char> buffer(size, '\0');
            if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
            std::error_code errorCode;
            const auto resolved = std::filesystem::weakly_canonical(buffer.data(), errorCode);
            return errorCode ? std::filesystem::path(buffer.data()).parent_path() : resolved.parent_path();
#elif defined(__linux__)
            std::error_code errorCode;
            const auto resolved = std::filesystem::read_symlink("/proc/self/exe", errorCode);
            return errorCode ? std::filesystem::path{} : resolved.parent_path();
#else
            return {};
#endif
        }

        // Résout un chemin relatif par rapport au dossier de l'exécutable en priorité (raccourci, CLI),
        // puis au répertoire de travail et aux dossiers classiques du projet.
        std::filesystem::path resolveModelPath(const std::string& configuredPath) {
            std::filesystem::path modelPath = IONs::pathFromUtf8(configuredPath);
            if (!modelPath.is_absolute()) {
                const auto exeDirectory = executableDirectory();
                const auto workingDirectory = std::filesystem::current_path();
                constexpr std::size_t CANDIDATE_PATH_COUNT = 5;
                const std::array<std::filesystem::path, CANDIDATE_PATH_COUNT> candidatePaths = {
                    exeDirectory.empty() ? std::filesystem::path{} : exeDirectory / modelPath,
                    modelPath,
                    workingDirectory.parent_path() / modelPath,
                    std::filesystem::path(STITCHING_PROJECT_ROOT) / modelPath,
                    workingDirectory / "build" / modelPath,
                };
                const auto found = std::find_if(candidatePaths.begin(), candidatePaths.end(), [](const auto& candidate) {
                    return !candidate.empty() && std::filesystem::is_regular_file(candidate);
                });
                if (found != candidatePaths.end()) {
                    modelPath = *found;
                }
            }

            // Erreur explicite si le modèle n'est pas trouvé, pour éviter des erreurs plus tard
            if (!std::filesystem::is_regular_file(modelPath)) {
                throw std::invalid_argument("LightGlue model not found: " + configuredPath + " (working directory: " +
                                            IONs::pathToUtf8(std::filesystem::current_path()) + ")");
            }
            return modelPath;
        }

        Ort::SessionOptions createSessionOptions(const std::string& configuredPath) {
            Ort::SessionOptions sessionOptions;

            // SetIntraOpNumThreads(0) (laisser ONNX Runtime décider) ne fonctionne pas correctement (du moins sur Mac) :
            // il utilise moins de 2 cœurs alors que d'autres sont disponibles. Si la détection échoue (0), on sécurise
            // à 1, et on garde 1 cœur libre pour le système afin d'éviter que l'ordinateur ne se fige.
            const unsigned int hardwareCoreCount = std::thread::hardware_concurrency();
            const unsigned int threadCount = (hardwareCoreCount > 1) ? (hardwareCoreCount - 1) : 1;
            sessionOptions.SetIntraOpNumThreads(static_cast<int>(std::min(threadCount, MAXIMUM_THREAD_COUNT)));

            sessionOptions.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);   // Évite que les threads se gênent
            sessionOptions.EnableCpuMemArena();                               // Limite l'utilisation du kernel_task
            sessionOptions.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

            // Accélération matérielle Apple Silicon. Les exports RACO/ALIKED sont optimisés pour TensorRT ; CoreML ne
            // supporte pas correctement certains opérateurs dynamiques de ce graphe.
            #if defined(STITCHING_HAS_COREML_PROVIDER)
            if (configuredPath.find("raco_aliked") == std::string::npos) {
                uint32_t coreMlFlags = 0;
                Ort::ThrowOnError(OrtSessionOptionsAppendExecutionProvider_CoreML(sessionOptions, coreMlFlags));
            }
            #else
            (void)configuredPath;
            #endif

            return sessionOptions;
        }

        cv::Point2f restorePoint(float x, float y, const PreparedImage& image) {
            const cv::Point2f point(x / image.scaleX, y / image.scaleY);
            if (point.x >= 0.f && point.x < static_cast<float>(image.originalSize.width) &&
                point.y >= 0.f && point.y < static_cast<float>(image.originalSize.height)) return point;

            // Garder le point invalide jusqu'au filtre du step, sans permettre à l'affinage de le déplacer.
            const float invalid = std::numeric_limits<float>::quiet_NaN();
            return {invalid, invalid};
        }

        // Le seuil métier ne s'applique qu'aux scores valides. Le filtre du step comptabilise les scores invalides.
        bool isBelowConfidenceThreshold(float score, float threshold) {
            return score >= 0.f && score < threshold;
        }

        std::vector<Ort::Value> runBatchModel(Ort::Session& session, const PreparedImage& imageA,
                                              const PreparedImage& imageB) {
            const auto inputName = session.GetInputNameAllocated(0, Ort::AllocatorWithDefaultOptions{});
            const std::array<const char*, BATCH_OUTPUT_COUNT> outputNames = {"keypoints", "matches", "mscores"};
            if (session.GetOutputCount() != outputNames.size()) {
                throw std::runtime_error("LightGlue: a batch model must return keypoints, matches and mscores.");
            }

            const cv::Mat& blobA = imageA.blob;
            const cv::Mat& blobB = imageB.blob;
            if (blobA.size[1] != blobB.size[1] || blobA.size[2] != blobB.size[2] || blobA.size[3] != blobB.size[3]) {
                throw std::runtime_error("LightGlue: both strips must have the same size after preprocessing in batch mode.");
            }

            std::vector<float> batchData;
            batchData.reserve(blobA.total() + blobB.total());
            batchData.insert(batchData.end(), blobA.ptr<float>(), blobA.ptr<float>() + blobA.total());
            batchData.insert(batchData.end(), blobB.ptr<float>(), blobB.ptr<float>() + blobB.total());
            const std::array<int64_t, 4> batchShape = {2, blobA.size[1], blobA.size[2], blobA.size[3]};
            const auto memoryInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            const auto inputTensor = Ort::Value::CreateTensor<float>(memoryInfo, batchData.data(), batchData.size(),
                                                                     batchShape.data(), batchShape.size());

            const std::array<const char*, 1> inputNames = {inputName.get()};
            auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames.data(), &inputTensor, 1,
                                       outputNames.data(), outputNames.size());
            if (outputs.size() != outputNames.size()) {
                throw std::runtime_error("LightGlue: expected three batch outputs.");
            }
            return outputs;
        }

        cv::Point2f readKeypoint(const Ort::Value& keypoints, std::size_t pointIndex, const PreparedImage& image) {
            const std::size_t offset = pointIndex * COORDINATES_PER_POINT;
            if (keypoints.GetTensorTypeAndShapeInfo().GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                const auto* values = keypoints.GetTensorData<float>();
                return restorePoint(values[offset], values[offset + 1], image);
            }
            const auto* values = keypoints.GetTensorData<int64_t>();
            return restorePoint(static_cast<float>(values[offset]), static_cast<float>(values[offset + 1]), image);
        }

        void checkBatchOutputs(const std::vector<Ort::Value>& outputs) {
            const auto keypointsInfo = outputs[0].GetTensorTypeAndShapeInfo();
            const auto matchesInfo = outputs[1].GetTensorTypeAndShapeInfo();
            const auto scoresInfo = outputs[2].GetTensorTypeAndShapeInfo();
            const auto keypointsType = keypointsInfo.GetElementType();
            if ((keypointsType != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
                 keypointsType != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) ||
                matchesInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
                scoresInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                throw std::runtime_error("LightGlue: unexpected batch output types.");
            }

            const auto keypointsShape = keypointsInfo.GetShape();
            const auto matchesShape = matchesInfo.GetShape();
            const auto scoresShape = scoresInfo.GetShape();
            if (keypointsShape.size() != 3 || keypointsShape[0] != 2 || keypointsShape[2] != 2 ||
                matchesShape.size() != 2 || matchesShape[1] != 3 || scoresShape.size() != 1 ||
                matchesShape[0] != scoresShape[0]) {
                throw std::runtime_error("LightGlue: unexpected batch output shapes.");
            }
        }

        // Pour une paire, le batch entrelacé est [image A, image B] : les points de B suivent ceux de A.
        void appendBatchMatches(const std::vector<Ort::Value>& outputs, const MatchExtractionContext& context,
                                DataNs::Matches& matches) {
            const auto keypointCount = static_cast<std::size_t>(outputs[0].GetTensorTypeAndShapeInfo().GetShape()[1]);
            const auto matchCount = static_cast<std::size_t>(outputs[1].GetTensorTypeAndShapeInfo().GetShape()[0]);
            const auto* matchTriples = outputs[1].GetTensorData<int64_t>();
            const auto* scores = outputs[2].GetTensorData<float>();

            for (std::size_t matchIndex = 0; matchIndex < matchCount; ++matchIndex) {
                const int64_t* triple = matchTriples + matchIndex * VALUES_PER_BATCH_MATCH;
                if (triple[0] != 0) {
                    throw std::runtime_error("LightGlue: unexpected batch index.");
                }
                if (triple[1] < 0 || triple[2] < 0 || static_cast<std::size_t>(triple[1]) >= keypointCount ||
                    static_cast<std::size_t>(triple[2]) >= keypointCount) {
                    throw std::runtime_error("LightGlue: batch keypoint index out of range.");
                }
                if (isBelowConfidenceThreshold(scores[matchIndex], context.minConfidence)) {
                    continue;
                }
                const auto indexA = static_cast<std::size_t>(triple[1]);
                const auto indexB = keypointCount + static_cast<std::size_t>(triple[2]);
                matches.pointsInA.push_back(readKeypoint(outputs[0], indexA, context.imageA));
                matches.pointsInB.push_back(readKeypoint(outputs[0], indexB, context.imageB));
                matches.confidenceScores.push_back(scores[matchIndex]);
            }
        }

        std::vector<Ort::Value> runPairModel(Ort::Session& session, PreparedImage& imageA, PreparedImage& imageB) {
            const auto memoryInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            const auto createTensor = [&memoryInfo](cv::Mat& blob) {
                const std::array<int64_t, 4> shape = {1, blob.size[1], blob.size[2], blob.size[3]};
                return Ort::Value::CreateTensor<float>(memoryInfo, blob.ptr<float>(), blob.total(), shape.data(), shape.size());
            };
            std::vector<Ort::Value> inputs;
            inputs.push_back(createTensor(imageA.blob));
            inputs.push_back(createTensor(imageB.blob));

            // Noms des nœuds d'entrée/sortie (à adapter selon l'export ONNX -> vérifié via Netron)
            const std::array<const char*, 2> inputNames = {"image0", "image1"};
            const std::array<const char*, PAIR_OUTPUT_COUNT> outputNames = {"matches0", "matches1", "mscores0",
                                                                            "mscores1", "kpts0", "kpts1"};
            auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames.data(), inputs.data(), inputs.size(),
                                       outputNames.data(), outputNames.size());
            if (outputs.size() != PAIR_OUTPUT_COUNT) {
                throw std::runtime_error("LightGlue: the model must return exactly 6 tensors.");
            }
            return outputs;
        }

        void checkPairOutputs(const std::vector<Ort::Value>& outputs) {
            const auto elementType = [&outputs](std::size_t output) {
                return outputs[output].GetTensorTypeAndShapeInfo().GetElementType();
            };
            const auto elementCount = [&outputs](std::size_t output) {
                return outputs[output].GetTensorTypeAndShapeInfo().GetElementCount();
            };

            if (elementType(MATCHES0) != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
                elementType(MATCHES1) != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
                throw std::runtime_error("LightGlue: matches0 and matches1 must be INT64 tensors.");
            }
            if (elementType(MSCORES0) != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                elementType(MSCORES1) != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                elementCount(MSCORES0) != elementCount(MATCHES0)) {
                throw std::runtime_error("LightGlue: mscores must be FLOAT tensors with one score per matches0 entry.");
            }
            if (elementType(KPTS0) != elementType(KPTS1) || (elementType(KPTS0) != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
                                                             elementType(KPTS0) != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64)) {
                throw std::runtime_error("LightGlue: kpts0 and kpts1 must have the same type, FLOAT or INT64.");
            }
            if (elementCount(KPTS0) % COORDINATES_PER_POINT != 0 || elementCount(KPTS1) % COORDINATES_PER_POINT != 0 ||
                elementCount(KPTS0) / COORDINATES_PER_POINT < elementCount(MATCHES0)) {
                throw std::runtime_error("LightGlue: kpts0/kpts1 tensor sizes are incompatible with matches0.");
            }
        }

        void appendPairMatches(const std::vector<Ort::Value>& outputs, const MatchExtractionContext& context,
                               DataNs::Matches& matches) {
            const std::size_t matchElementCount = outputs[MATCHES0].GetTensorTypeAndShapeInfo().GetElementCount();
            const std::size_t keypoints1Count =
                outputs[KPTS1].GetTensorTypeAndShapeInfo().GetElementCount() / COORDINATES_PER_POINT;
            const auto* matchedIndexes = outputs[MATCHES0].GetTensorData<int64_t>();
            const auto* scores = outputs[MSCORES0].GetTensorData<float>();

            for (std::size_t keypointIndex = 0; keypointIndex < matchElementCount; ++keypointIndex) {
                const int64_t matchedIndex = matchedIndexes[keypointIndex];
                if (matchedIndex < 0) {
                    continue;
                }
                if (static_cast<std::size_t>(matchedIndex) >= keypoints1Count) {
                    throw std::runtime_error("LightGlue: matches0 contains an index out of range in kpts1.");
                }
                if (isBelowConfidenceThreshold(scores[keypointIndex], context.minConfidence)) {
                    continue;
                }
                matches.pointsInA.push_back(readKeypoint(outputs[KPTS0], keypointIndex, context.imageA));
                matches.pointsInB.push_back(readKeypoint(outputs[KPTS1], static_cast<std::size_t>(matchedIndex), context.imageB));
                matches.confidenceScores.push_back(scores[keypointIndex]);
            }
        }

        // Lance le modèle sur les deux bandes et ajoute les correspondances assez sûres à matches.
        void collectMatches(Ort::Session& session, MatchExtractionContext& context, DataNs::Matches& matches) {
            if (session.GetInputCount() == 1) {
                const auto outputs = runBatchModel(session, context.imageA, context.imageB);
                checkBatchOutputs(outputs);
                appendBatchMatches(outputs, context, matches);
            } else if (session.GetInputCount() == 2) {
                const auto outputs = runPairModel(session, context.imageA, context.imageB);
                checkPairOutputs(outputs);
                appendPairMatches(outputs, context, matches);
            } else {
                throw std::runtime_error("LightGlue: unsupported number of ONNX inputs.");
            }
        }

        float parseMinConfidence(const Json& parameters) {
            const float value = parameters.value("min_confidence", DEFAULT_MINIMUM_CONFIDENCE_SCORE);
            if (!std::isfinite(value) || value < 0.f || value > 1.f) {
                throw std::invalid_argument("LightGlue: min_confidence must be finite and in [0, 1]");
            }
            return value;
        }

        std::size_t parseMaxMatches(const Json& parameters) {
            if (!parameters.contains("max_matches")) {
                return DEFAULT_MAXIMUM_MATCHES;
            }
            const Json& rawValue = parameters.at("max_matches");
            if (!rawValue.is_number_integer()) {
                throw std::invalid_argument("LightGlue: max_matches must be a non-negative integer");
            }
            const auto value = rawValue.get<std::int64_t>();
            if (value < 0) {
                throw std::invalid_argument("LightGlue: max_matches must be a non-negative integer");
            }
            return static_cast<std::size_t>(value);
        }

        bool isValidMatchCandidate(const DataNs::Matches& matches, std::size_t index) {
            const auto& pointA = matches.pointsInA[index];
            const auto& pointB = matches.pointsInB[index];
            const float score = matches.confidenceScores[index];
            return std::isfinite(pointA.x) && std::isfinite(pointA.y) &&
                   std::isfinite(pointB.x) && std::isfinite(pointB.y) &&
                   std::isfinite(score) && score >= 0.f && score <= 1.f;
        }

        void reorderMatchesByIndices(DataNs::Matches& matches, const std::vector<std::size_t>& order,
                                     std::size_t count) {
            DataNs::Matches trimmed;
            trimmed.pointsInA.reserve(count);
            trimmed.pointsInB.reserve(count);
            trimmed.confidenceScores.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t sourceIndex = order[i];
                trimmed.pointsInA.push_back(matches.pointsInA[sourceIndex]);
                trimmed.pointsInB.push_back(matches.pointsInB[sourceIndex]);
                trimmed.confidenceScores.push_back(matches.confidenceScores[sourceIndex]);
            }
            matches.pointsInA = std::move(trimmed.pointsInA);
            matches.pointsInB = std::move(trimmed.pointsInB);
            matches.confidenceScores = std::move(trimmed.confidenceScores);
        }

        // Trie les correspondances par confiance décroissante (en privilégiant les points valides pour qu'un NaN
        // de restorePoint() n'évince jamais un point valide) puis ne conserve que les `maxMatches` meilleures.
        void keepTopMatchesByConfidence(DataNs::Matches& matches, std::size_t maxMatches) {
            const std::size_t count = matches.pointsInA.size();
            if (count <= 1 || matches.pointsInB.size() != count || matches.confidenceScores.size() != count) {
                return;
            }
            const std::size_t keepCount = (maxMatches == 0) ? count : std::min(count, maxMatches);
            std::vector<std::size_t> order(count);
            std::iota(order.begin(), order.end(), std::size_t{0});
            const auto isBetter = [&matches](std::size_t left, std::size_t right) {
                const bool leftValid = isValidMatchCandidate(matches, left);
                const bool rightValid = isValidMatchCandidate(matches, right);
                if (leftValid != rightValid) return leftValid;
                if (leftValid && matches.confidenceScores[left] != matches.confidenceScores[right]) {
                    return matches.confidenceScores[left] > matches.confidenceScores[right];
                }
                return left < right;
            };
            if (keepCount < count) {
                std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(keepCount),
                                  order.end(), isBetter);
            } else {
                std::sort(order.begin(), order.end(), isBetter);
            }
            reorderMatchesByIndices(matches, order, keepCount);
        }

        double computeReductionScale(const MatchExtractionContext& extraction) {
            return std::max({
                1.0 / static_cast<double>(extraction.imageA.scaleX),
                1.0 / static_cast<double>(extraction.imageA.scaleY),
                1.0 / static_cast<double>(extraction.imageB.scaleX),
                1.0 / static_cast<double>(extraction.imageB.scaleY),
            });
        }

        // ONNX Runtime n'autorise qu'un seul Ort::Env actif par processus : on le partage entre toutes les sessions.
        Ort::Env& sharedOnnxEnvironment() {
            static Ort::Env environment{ORT_LOGGING_LEVEL_WARNING, "LightGlue"};
            return environment;
        }

    }

    struct LightGlueMatcherClass::SessionState {
        Json parameters;
        float minConfidence = DEFAULT_MINIMUM_CONFIDENCE_SCORE;
        std::size_t maxMatches = DEFAULT_MAXIMUM_MATCHES;
        // Permet de ne pas recharger le modèle à chaque paire d'images
        std::unique_ptr<Ort::Session> session;
    };

    LightGlueMatcherClass::~LightGlueMatcherClass() = default;

    LightGlueMatcherClass::LightGlueMatcherClass() : LightGlueMatcherClass(Json::object()) {}

    // Cherche le fichier du modèle ONNX sélectionné et initialise la session ONNX
    LightGlueMatcherClass::LightGlueMatcherClass(const Json& initialParameters)
        : state(std::make_unique<SessionState>()) {
        state->parameters = initialParameters.is_null() ? Json::object() : initialParameters;
        state->minConfidence = parseMinConfidence(state->parameters);
        state->maxMatches = parseMaxMatches(state->parameters);

        // Lire le chemin du modèle passé par la configuration du pipeline
        const auto configuredPath = state->parameters.value("model_path", std::string{});
        if (configuredPath.empty()) {
            throw std::invalid_argument("LightGlue model_path is missing");
        }

        const std::filesystem::path modelPath = resolveModelPath(configuredPath);
        state->parameters["model_path"] = IONs::pathToUtf8(modelPath);

        // La session est gardée dans le pointeur intelligent, pour la méthode match() : sa mémoire est libérée
        // automatiquement quand l'objet LightGlueMatcherClass est détruit.
        const Ort::SessionOptions sessionOptions = createSessionOptions(configuredPath);
        state->session = std::make_unique<Ort::Session>(sharedOnnxEnvironment(), modelPath.c_str(), sessionOptions);
    }

    bool LightGlueMatcherClass::match(const cv::Mat& imageA, const cv::Mat& imageB, const DataNs::PairContext& context,
                                      DataNs::Matches& matches) {
        matches = DataNs::Matches{};
        if (imageA.empty() || imageB.empty()) return false;
        if (!state->session) throw std::runtime_error("LightGlue: the ONNX session is not initialized.");
        // Les images transmises sont déjà les bandes d'overlap prédécoupées.
        (void)context;

        Ort::Session& session = *state->session;
        const bool useGreyscale = modelExpectsGreyscale(session);
        MatchExtractionContext extraction{
            preprocessImage(imageA, useGreyscale),
            preprocessImage(imageB, useGreyscale),
            state->minConfidence,
        };
        collectMatches(session, extraction, matches);
        if (matches.pointsInA.empty()) return false;
        keepTopMatchesByConfidence(matches, state->maxMatches);
        StitchingNs::refineMatchesAtFullResolution(imageA, imageB, matches, computeReductionScale(extraction));
        return true;
    }

}
