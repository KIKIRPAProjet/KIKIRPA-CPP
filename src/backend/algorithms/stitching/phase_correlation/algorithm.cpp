// src/backend/algorithms/stitching/phase_correlation/algorithm.cpp
#include "algorithms/stitching/phase_correlation/algorithm.h"

#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/phase_correlation/preparation.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <vector>

namespace PhaseCorrelationNs {

    namespace {

        constexpr double PI = 3.14159265358979323846;
        constexpr double EPSILON = 1e-12;                   // évite la division par 0 dans le spectre croisé
        constexpr int PEAK_RADIUS = 10;                     // px : voisinage du pic exclu pour chercher le second (au plus)
        constexpr double CORNER_QUALITY = 0.01;             // goodFeaturesToTrack : fraction du meilleur coin
        constexpr int CANDIDATES_PER_POINT = 3;             // candidats testés pour chaque point demandé
        constexpr double MINIMUM_VALID_PATCH_FRACTION = 0.5;   // part minimale de pixels non vides dans un patch
        constexpr double UPSAMPLED_GRID_EXTENT = 1.5;       // px : côté de la grille suréchantillonnée autour du pic entier
        constexpr double NO_MARGIN = std::numeric_limits<double>::infinity();   // pic cherché partout
        constexpr uchar MASK_ON = 255;                      // pixel retenu dans un masque 8 bits OpenCV

        // Indice frequencyIndex ramené dans ]-sampleCount/2, sampleCount/2] (décalage signé, comme
        // np.fft.fftfreq(n) · n).
        int signedShift(int frequencyIndex, int sampleCount) {
            // La transformée de Fourier est périodique : un indice au-delà de la moitié est un décalage négatif
            return frequencyIndex <= (sampleCount - 1) / 2 ? frequencyIndex : frequencyIndex - sampleCount;
        }

        // Fréquence de l'indice frequencyIndex pour sampleCount échantillons (np.fft.fftfreq).
        double frequencyOf(int frequencyIndex, int sampleCount) {
            return signedShift(frequencyIndex, sampleCount) / static_cast<double>(sampleCount);
        }

        // Spectre d'une image : vides remplis, moyenne retirée, fenêtre de Hann, DFT complexe.
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : l'image, puis la fenêtre qui lui est appliquée
        cv::Mat computeSpectrum(const cv::Mat& image, const cv::Mat& hannWindow) {
            const cv::Mat filledImage = PreparationClass::fillEmptyPixels(image);
            cv::Mat spectrum;
            cv::dft((filledImage - cv::mean(filledImage)[0]).mul(hannWindow), spectrum, cv::DFT_COMPLEX_OUTPUT);
            return spectrum;
        }

        // Plus grande taille rapide pour la DFT (produit de 2, 3 et 5) au plus égale à `size`.
        int largestFastDftSize(int size) {
            int fastSize = size;
            while (fastSize > 1 && cv::getOptimalDFTSize(fastSize) != fastSize) --fastSize;   // quelques pas au plus
            return fastSize;
        }

        // spectrumA · conj(spectrumB) / |spectrumA · conj(spectrumB)| : seule la phase (donc la position) est conservée.
        // NOLINTNEXTLINE(readability-function-size) -- Normalisation parallèle du spectre croisé complexe.
        cv::Mat normalizeCrossSpectrum(const cv::Mat& spectrumA, const cv::Mat& spectrumB) {
            cv::Mat crossSpectrum;
            cv::mulSpectrums(spectrumA, spectrumB, crossSpectrum, 0, /*conjB=*/true);
            cv::parallel_for_(cv::Range(0, crossSpectrum.rows), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    auto* rowValues = crossSpectrum.ptr<cv::Vec2f>(row);
                    for (int column = 0; column < crossSpectrum.cols; ++column) {
                        const double re = rowValues[column][0];
                        const double im = rowValues[column][1];
                        const auto invNorm = static_cast<float>(1.0 / (std::sqrt(re * re + im * im) + EPSILON));
                        rowValues[column][0] *= invNorm;
                        rowValues[column][1] *= invNorm;
                    }
                }
            });
            return crossSpectrum;
        }

        // Spectre croisé normalisé de deux images de même taille (float32), fenêtre de Hann appliquée. Les deux images
        // sont d'abord recadrées à la plus grande taille rapide pour la DFT, en gardant leur coin haut-gauche : le
        // décalage entre elles et l'origine des positions ne changent pas.
        cv::Mat computeCrossSpectrum(const cv::Mat& imageA, const cv::Mat& imageB) {
            // Une taille dont un facteur premier est grand (findContentRectangle peut en donner) rend la DFT très lente.
            // On recadre au lieu de compléter par des zéros : une bande de zéros n'a pas de contenu, et elle a fait
            // accepter une paire fausse dans l'étude de confiance. On perd au plus quelques % de chaque côté.
            const cv::Rect fastArea(0, 0, largestFastDftSize(imageA.cols), largestFastDftSize(imageA.rows));
            // Fenêtre de Hann : sans elle, les bords de l'image créent un faux pic en (0, 0)
            cv::Mat hannWindow;
            cv::createHanningWindow(hannWindow, fastArea.size(), CV_32F);
            return normalizeCrossSpectrum(computeSpectrum(imageA(fastArea), hannWindow),
                                          computeSpectrum(imageB(fastArea), hannWindow));
        }

        // exp(-2π²σ²(u² + v²)) : multiplier le spectre par ce filtre floute la surface (σ = smoothingSigma px).
        // Deux canaux identiques, pour multiplier directement un spectre complexe.
        // NOLINTNEXTLINE(readability-function-size) -- Précalcul séparable 1D + remplissage parallèle 2D du filtre gaussien.
        cv::Mat buildGaussianFilter(cv::Size size, double smoothingSigma) {
            cv::Mat gaussianFilter(size, CV_32FC2);
            const double exponentFactor = -2 * PI * PI * smoothingSigma * smoothingSigma;
            std::vector<double> expX(static_cast<std::size_t>(size.width));
            for (int column = 0; column < size.width; ++column) {
                const double frequencyX = frequencyOf(column, size.width);
                expX[static_cast<std::size_t>(column)] = std::exp(exponentFactor * frequencyX * frequencyX);
            }
            std::vector<double> expY(static_cast<std::size_t>(size.height));
            for (int row = 0; row < size.height; ++row) {
                const double frequencyY = frequencyOf(row, size.height);
                expY[static_cast<std::size_t>(row)] = std::exp(exponentFactor * frequencyY * frequencyY);
            }
            cv::parallel_for_(cv::Range(0, size.height), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    auto* rowValues = gaussianFilter.ptr<cv::Vec2f>(row);
                    const double factorY = expY[static_cast<std::size_t>(row)];
                    for (int column = 0; column < size.width; ++column) {
                        const auto attenuation = static_cast<float>(factorY * expX[static_cast<std::size_t>(column)]);
                        rowValues[column] = cv::Vec2f(attenuation, attenuation);
                    }
                }
            });
            return gaussianFilter;
        }

        // DFT inverse normalisée, partie réelle.
        cv::Mat inverseRealPart(const cv::Mat& spectrum) {
            cv::Mat realImage;
            cv::idft(spectrum, realImage, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT);
            return realImage;
        }

        // Surface de corrélation lissée par un flou gaussien de smoothingSigma px (non centrée : décalage nul en (0, 0)).
        cv::Mat computeSmoothedSurface(const cv::Mat& crossSpectrum, double smoothingSigma) {
            // La surface brute donne le même poids à toutes les fréquences. Le grain du capteur et les motifs
            // fixes de l'acquisition (hautes fréquences) y créent de faux pics fins, parfois plus hauts que le vrai.
            // Lisser la surface revient à réduire le poids des hautes fréquences : le vrai pic, porté aussi
            // par les basses fréquences, ressort.
            return inverseRealPart(crossSpectrum.mul(buildGaussianFilter(crossSpectrum.size(), smoothingSigma)));
        }

        // Masque 8 bits (taille de la surface) des décalages |dx|, |dy| ≤ searchMargin ; vide si searchMargin = NO_MARGIN.
        cv::Mat buildAllowedMask(cv::Size size, double searchMargin) {
            if (!std::isfinite(searchMargin)) return {};
            // La surface n'est pas centrée : l'indice k correspond au décalage signé signedShift(k, n)
            cv::Mat allowedMask(size, CV_8U);
            for (int row = 0; row < size.height; ++row) {
                auto* rowValues = allowedMask.ptr<uchar>(row);
                const bool isRowInMargin = std::abs(signedShift(row, size.height)) <= searchMargin;
                for (int column = 0; column < size.width; ++column)
                    rowValues[column] = isRowInMargin && std::abs(signedShift(column, size.width)) <= searchMargin ? MASK_ON : 0;
            }
            return allowedMask;
        }

        // Indices (x, y) du maximum de la surface parmi les décalages autorisés (masque vide = partout).
        cv::Point locatePeak(const cv::Mat& surface, const cv::Mat& allowedMask) {
            cv::Point peakPixel;
            cv::minMaxLoc(surface, nullptr, nullptr, nullptr, &peakPixel, allowedMask);
            return peakPixel;
        }

        // Noyau complexe (gridSize × sampleCount) : exp(2iπ · k · s_j / n), k fréquence signée, s_j = gridStart + j · step.
        // Multiplier un spectre par ce noyau évalue sa transformée inverse aux décalages s_j le long d'un axe.
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : l'axe (sampleCount), puis la grille (début, pas, taille)
        cv::Mat buildDftKernel(int sampleCount, double gridStart, double gridStep, int gridSize) {
            // Fréquences signées : pour un décalage non entier, c'est l'interpolation de Fourier (la même que np.fft)
            cv::Mat kernel(gridSize, sampleCount, CV_32FC2);
            for (int gridIndex = 0; gridIndex < gridSize; ++gridIndex) {
                auto* rowValues = kernel.ptr<cv::Vec2f>(gridIndex);
                const double shift = gridStart + gridIndex * gridStep;
                for (int frequencyIndex = 0; frequencyIndex < sampleCount; ++frequencyIndex) {
                    const double angle = 2 * PI * signedShift(frequencyIndex, sampleCount) * shift / sampleCount;
                    rowValues[frequencyIndex] = cv::Vec2f(static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle)));
                }
            }
            return kernel;
        }

        // Sommet de la parabole passant par les valeurs (gauche, centre, droite) aux abscisses -1, 0 et 1 : dans
        // [-0,5 ; 0,5] quand le centre est le plus haut ; 0 si la parabole n'a pas de maximum.
        double parabolaVertex(const cv::Vec3d& values) {
            const double curvature = values[0] - 2 * values[1] + values[2];
            return curvature < 0 ? (values[0] - values[2]) / (2 * curvature) : 0.0;
        }

        // Partie réelle de la transformée inverse du spectre croisé, évaluée sur la grille gridSize × gridSize de pas
        // gridStep qui commence en gridStart (dx, dy), au facteur 1/N près.
        cv::Mat evaluateUpsampledGrid(const cv::Mat& crossSpectrum, cv::Point2d gridStart, double gridStep, int gridSize) {
            // Suréchantillonner toute la surface (zéro-padding ×facteur) serait hors de portée sur des bandes de plusieurs
            // milliers de px. On évalue exactement la transformée inverse sur une petite grille autour du pic entier, par
            // deux produits matriciels : grille = Ky · croisé · Kxᵀ, coût proportionnel à (taille de la grille) × pixels.
            cv::Mat rowProducts, grid;
            cv::gemm(buildDftKernel(crossSpectrum.rows, gridStart.y, gridStep, gridSize), crossSpectrum, 1.0, cv::noArray(), 0.0,
                     rowProducts);
            cv::gemm(rowProducts, buildDftKernel(crossSpectrum.cols, gridStart.x, gridStep, gridSize).t(), 1.0, cv::noArray(), 0.0,
                     grid);
            cv::Mat realGrid;
            cv::extractChannel(grid, realGrid, 0);
            return realGrid;
        }

        // Décalage (dx, dy) sous-pixel du maximum de la surface brute, cherché à ±UPSAMPLED_GRID_EXTENT/2 px autour du
        // pic entier par DFT suréchantillonnée du spectre croisé (Guizar-Sicairos 2008), au pas de 1/upsamplingFactor px,
        // puis entre deux pas par une parabole.
        cv::Point2d refinePeak(const cv::Mat& crossSpectrum, cv::Point2d integerPeak, int upsamplingFactor) {
            const int gridSize = static_cast<int>(std::ceil(UPSAMPLED_GRID_EXTENT * upsamplingFactor));
            const double gridStep = 1.0 / upsamplingFactor;
            const int halfGridSize = gridSize / 2;   // division entière voulue : le pic entier est un point de la grille
            const double gridStartX = integerPeak.x - halfGridSize * gridStep;
            const double gridStartY = integerPeak.y - halfGridSize * gridStep;

            // Le facteur 1/N de la transformée inverse ne change pas la position du maximum
            const cv::Mat realGrid = evaluateUpsampledGrid(crossSpectrum, {gridStartX, gridStartY}, gridStep, gridSize);
            cv::Point bestPixel;
            cv::minMaxLoc(realGrid, nullptr, nullptr, nullptr, &bestPixel);
            // Entre deux points de la grille : parabole sur le meilleur point et ses deux voisins, sur chaque axe
            // (sauf au bord de la grille). Au pas de 1/10 px, le sommet du pic est assez lisse pour qu'elle approche
            // la précision d'une grille au 1/100 px, pour un coût négligeable.
            cv::Point2d vertex(0, 0);
            const auto gridValue = [&realGrid](cv::Point point) { return static_cast<double>(realGrid.at<float>(point)); };
            if (bestPixel.x > 0 && bestPixel.x < realGrid.cols - 1)
                vertex.x = parabolaVertex({gridValue(bestPixel - cv::Point(1, 0)), gridValue(bestPixel),
                                           gridValue(bestPixel + cv::Point(1, 0))});
            if (bestPixel.y > 0 && bestPixel.y < realGrid.rows - 1)
                vertex.y = parabolaVertex({gridValue(bestPixel - cv::Point(0, 1)), gridValue(bestPixel),
                                           gridValue(bestPixel + cv::Point(0, 1))});
            return {gridStartX + (bestPixel.x + vertex.x) * gridStep, gridStartY + (bestPixel.y + vertex.y) * gridStep};
        }

        // Translation (shiftY, shiftX) telle que a(y, x) ≈ b(y - shiftY, x - shiftX), pour deux images de même taille.
        // Le pic est cherché parmi les décalages |dx|, |dy| ≤ searchMargin (NO_MARGIN : partout), précision
        // 1/upsamplingFactor px (upsamplingFactor = 1 : pic entier de la surface lissée, sans raffinement).
        // NOLINTNEXTLINE(readability-function-size,bugprone-easily-swappable-parameters) : les images, puis les réglages
        Correlation correlatePhase(const cv::Mat& imageA, const cv::Mat& imageB, double smoothingSigma, double searchMargin,
                                   int upsamplingFactor) {
            const cv::Mat crossSpectrum = computeCrossSpectrum(imageA, imageB);
            const cv::Mat smoothedSurface = computeSmoothedSurface(crossSpectrum, smoothingSigma);
            const cv::Size surfaceSize = smoothedSurface.size();   // taille de la DFT, au moins celle des images

            // Le pic entier est cherché sur la surface lissée : il est plus large mais reste symétrique autour du vrai
            // décalage. Sur la surface brute, quand le pic est faible, le pixel le plus haut est parfois un grain
            // de bruit voisin (erreur de 1 à 2 px).
            // Seulement dans la marge du rail : un pic plus haut au-delà ne peut pas être le bon (motif répétitif,
            // fond uni), le rail ne peut pas s'être trompé d'autant.
            const cv::Mat allowedMask = buildAllowedMask(surfaceSize, searchMargin);
            const cv::Point peakPixel = locatePeak(smoothedSurface, allowedMask);
            const cv::Point2d integerShift(signedShift(peakPixel.x, surfaceSize.width), signedShift(peakPixel.y, surfaceSize.height));

            // La fraction de pixel est calculée sur le spectre brut : le lissage déplace légèrement le sommet du pic,
            // et une parabole sur trois valeurs entières est tirée vers l'entier le plus proche.
            // Au pixel près (première passe), on garde le pic de la surface lissée : celui de la surface brute est
            // parfois un grain de bruit voisin.
            const cv::Point2d shift = upsamplingFactor > 1 ? refinePeak(crossSpectrum, integerShift, upsamplingFactor)
                                                           : integerShift;
            return Correlation{shift.y, shift.x, peakPixel, smoothedSurface, allowedMask};
        }

        // Hauteur du pic `peakPixel` de la surface / celle du second, cherché parmi les décalages |dx|, |dy| ≤
        // ambiguityMargin (NO_MARGIN : partout), hors d'un carré de ±PEAK_RADIUS px autour du premier.
        // Paramètres : la zone de recherche (surface, marge), puis le pic, puis le lissage de la surface.
        // Le carré est réduit à ±ambiguityMargin/2 pour laisser une zone où chercher ; vide si ce rayon est plus petit
        // que smoothingSigma : le « second pic » serait le flanc du premier, élargi par le lissage, et le test n'aurait
        // pas de sens (il rejetterait des mesures justes).
        std::optional<double> computePeakRatio(const cv::Mat& surface, double ambiguityMargin, cv::Point peakPixel,
                                               double smoothingSigma) {
            // Proche de 1 : deux positions se valent, la mesure est ambiguë. Nettement au-dessus de 1 : pic franc.
            const double radius = std::min(static_cast<double>(PEAK_RADIUS), std::floor(ambiguityMargin / 2));   // NO_MARGIN : PEAK_RADIUS
            if (radius < std::max(1.0, smoothingSigma)) return std::nullopt;
            const auto peakRadius = static_cast<int>(radius);
            const int height = surface.rows, width = surface.cols;
            const float peakHeight = surface.at<float>(peakPixel);

            // Le second pic est cherché lui aussi dans la marge : un pic hors marge ne rend pas la mesure ambiguë,
            // puisqu'il ne peut pas être le bon.
            cv::Mat maskedSurface = surface.clone();
            const cv::Mat ambiguityMask = buildAllowedMask(surface.size(), ambiguityMargin);
            if (!ambiguityMask.empty()) maskedSurface.setTo(-std::numeric_limits<double>::infinity(), ~ambiguityMask);

            // La surface est périodique : un pic collé à un bord déborde de l'autre côté.
            // Même voisinage que le Python (pic ramené au centre, carré tronqué aux bords), en indices modulo.
            const int centerY = height / 2, centerX = width / 2;
            for (int offsetY = std::max(-peakRadius, -centerY); offsetY <= std::min(peakRadius, height - 1 - centerY); ++offsetY)
                for (int offsetX = std::max(-peakRadius, -centerX); offsetX <= std::min(peakRadius, width - 1 - centerX); ++offsetX)
                    maskedSurface.at<float>((peakPixel.y + offsetY + height) % height, (peakPixel.x + offsetX + width) % width) =
                        -std::numeric_limits<float>::infinity();

            double secondPeakHeight;
            cv::minMaxLoc(maskedSurface, nullptr, &secondPeakHeight);
            if (peakHeight <= 0.0F) return 0.0;
            return secondPeakHeight <= 0.0 ? std::numeric_limits<double>::infinity() : peakHeight / secondPeakHeight;
        }

        // Coins texturés et espacés, assez loin des bords pour que patch + correction restent dans la zone.
        std::vector<cv::Point2f> findCandidates(const Overlap& overlap, const Parameters& parameters) {
            if (parameters.maximumPointCount <= 0) return {};   // goodFeaturesToTrack interprète 0 comme « sans limite »
            cv::Mat candidateMask = PreparationClass::computeValidMask(overlap.regionA);
            candidateMask.rowRange(0, overlap.borderMargin).setTo(0);
            candidateMask.rowRange(candidateMask.rows - overlap.borderMargin, candidateMask.rows).setTo(0);
            candidateMask.colRange(0, overlap.borderMargin).setTo(0);
            candidateMask.colRange(candidateMask.cols - overlap.borderMargin, candidateMask.cols).setTo(0);
            if (cv::countNonZero(candidateMask) == 0) return {};

            cv::Mat image;
            PreparationClass::fillEmptyPixels(overlap.regionA).convertTo(image, CV_32F);
            std::vector<cv::Point2f> corners;
            cv::goodFeaturesToTrack(image, corners, CANDIDATES_PER_POINT * parameters.maximumPointCount, CORNER_QUALITY,
                                    parameters.minimumPointSpacing, candidateMask);
            return corners;
        }

        // Corrélation normalisée entre deux patchs de même taille, ramenée dans [0, 1].
        float computeNormalizedCrossCorrelation(const cv::Mat& patchA, const cv::Mat& patchB) {
            cv::Mat floatPatchA, floatPatchB, matchResult;
            PreparationClass::fillEmptyPixels(patchA).convertTo(floatPatchA, CV_32F);
            PreparationClass::fillEmptyPixels(patchB).convertTo(floatPatchB, CV_32F);
            cv::matchTemplate(floatPatchA, floatPatchB, matchResult, cv::TM_CCOEFF_NORMED);
            const float correlationValue = matchResult.at<float>(0, 0);
            // Patch uniforme : NCC indéfinie
            return std::isfinite(correlationValue) ? std::clamp(correlationValue, 0.f, 1.f) : 0.f;
        }

        // Translation locale autour d'un candidat ; vide si le patch est trop vide, incohérent
        // avec la translation globale ou ambigu.
        std::optional<Correspondence> measurePoint(const Overlap& overlap, cv::Point2f center,
                                                   const Measurement& globalMeasurement, const Parameters& parameters) {
            const int patchSize = parameters.patchSize;
            const cv::Rect patchRectangle(static_cast<int>(center.x) - patchSize / 2, static_cast<int>(center.y) - patchSize / 2,
                                          patchSize, patchSize);
            const cv::Mat patchA = overlap.regionA(patchRectangle), patchB = overlap.regionB(patchRectangle);
            const int minimumValidCount = static_cast<int>(MINIMUM_VALID_PATCH_FRACTION * patchSize * patchSize);
            if (cv::countNonZero(PreparationClass::computeValidMask(patchA)) < minimumValidCount ||
                cv::countNonZero(PreparationClass::computeValidMask(patchB)) < minimumValidCount) return std::nullopt;

            // Résidu local par rapport à la translation arrondie : patchA(y, x) ≈ patchB(y - dy, x - dx).
            // Pic cherché partout, sans marge : limiter la recherche à ±maximumLocalDeviation viderait le test du second
            // pic (tout le voisinage serait masqué) ; un pic local qui s'écarte de la globale est rejeté juste après.
            const Correlation localCorrelation = correlatePhase(patchA, patchB, parameters.localSmoothingSigma, NO_MARGIN,
                                                                parameters.upsamplingFactor);
            const cv::Point2d localTranslation(overlap.roundedTranslation.x + localCorrelation.shiftX,
                                               overlap.roundedTranslation.y + localCorrelation.shiftY);
            if (std::abs(localTranslation.x - globalMeasurement.translationX) > parameters.maximumLocalDeviation ||
                std::abs(localTranslation.y - globalMeasurement.translationY) > parameters.maximumLocalDeviation)
                return std::nullopt;
            const auto peakRatio = computePeakRatio(localCorrelation.surface, NO_MARGIN, localCorrelation.peakPixel,
                                                    parameters.localSmoothingSigma);
            if (peakRatio && *peakRatio < parameters.minimumPeakRatio) return std::nullopt;

            // Confiance mesurée sur le patch de B recalé au pixel près
            const cv::Rect shiftedPatchRectangle = patchRectangle - cv::Point(static_cast<int>(std::lround(localCorrelation.shiftX)),
                                                                              static_cast<int>(std::lround(localCorrelation.shiftY)));
            return Correspondence{center, localTranslation,
                                  computeNormalizedCrossCorrelation(patchA, overlap.regionB(shiftedPatchRectangle))};
        }

    }

    std::optional<Measurement> AlgorithmClass::measureGlobalTranslation(const Strips& strips, const Parameters& parameters) {
        const Correlation correlation = correlatePhase(strips.stripA, strips.stripB, parameters.smoothingSigma, strips.searchMargin,
                                                       parameters.upsamplingFactor);
        const auto peakRatio = computePeakRatio(correlation.surface, strips.ambiguityMargin, correlation.peakPixel,
                                                parameters.smoothingSigma);
        if (peakRatio && *peakRatio < parameters.minimumPeakRatio) return std::nullopt;   // deux positions se valent : ambiguë
        return Measurement{strips.origin.x + correlation.shiftX, strips.origin.y + correlation.shiftY,
                           peakRatio.value_or(std::numeric_limits<double>::infinity()), !peakRatio};
    }

    std::optional<Measurement> AlgorithmClass::refineGlobalTranslation(const Strips& commonArea, const Parameters& parameters) {
        const Correlation correlation = correlatePhase(commonArea.stripA, commonArea.stripB, parameters.smoothingSigma,
                                                       commonArea.searchMargin, parameters.upsamplingFactor);
        // Pic entier sur le bord de la marge : le vrai maximum est sans doute au-delà, la première passe s'est trompée
        // de plus que la marge. Mieux vaut échouer que renvoyer une translation tronquée au bord. Le test porte sur
        // le pic entier : le raffinement peut ramener un pic de bord jusqu'à 0,75 px vers l'intérieur.
        const cv::Point peakPixel = correlation.peakPixel;
        const int marginBorder = static_cast<int>(std::floor(commonArea.searchMargin));
        if (std::abs(signedShift(peakPixel.x, correlation.surface.cols)) >= marginBorder ||
            std::abs(signedShift(peakPixel.y, correlation.surface.rows)) >= marginBorder)
            return std::nullopt;
        // Second pic : cherché dans la marge du rail autour de la position de la première passe, et non dans les ±4 px
        // de la recherche (ce ne serait que le flanc du pic). La position a pu être mesurée par overlap-estimation, avec
        // d'autres réglages : ce contrôle applique ceux de l'appelant, sur la zone commune réelle. Le rapport est
        // seulement mesuré ici : c'est l'appelant qui le compare à minimumPeakRatio, pour expliquer un refus.
        const auto peakRatio = computePeakRatio(correlation.surface, commonArea.ambiguityMargin, peakPixel,
                                                parameters.smoothingSigma);
        return Measurement{commonArea.origin.x + correlation.shiftX, commonArea.origin.y + correlation.shiftY,
                           peakRatio.value_or(std::numeric_limits<double>::infinity()), !peakRatio};
    }

    Diagnostic AlgorithmClass::diagnoseGlobalTranslation(const Strips& strips, const Parameters& parameters) {
        // Même surface que measureGlobalTranslation, sans sous-pixel : seul l'endroit du pic compte pour expliquer
        // l'échec. Le surcoût (une corrélation de plus) n'est payé que lorsque la mesure a déjà échoué.
        const cv::Mat smoothedSurface = computeSmoothedSurface(computeCrossSpectrum(strips.stripA, strips.stripB),
                                                               parameters.smoothingSigma);
        const cv::Mat marginMask = buildAllowedMask(smoothedSurface.size(), strips.searchMargin);
        const cv::Point peakPixel = locatePeak(smoothedSurface, cv::Mat());
        const cv::Point2d unconstrainedPeak(signedShift(peakPixel.x, smoothedSurface.cols),
                                            signedShift(peakPixel.y, smoothedSurface.rows));

        // Appelée seulement après un refus sur le rapport : le test a donc pu être fait (valeur par défaut jamais prise)
        const double sigma = parameters.smoothingSigma;
        Diagnostic diagnostic;
        diagnostic.peakRatioInMargin =
            computePeakRatio(smoothedSurface, strips.ambiguityMargin, locatePeak(smoothedSurface, marginMask), sigma).value_or(0.0);
        diagnostic.unconstrainedPeak = unconstrainedPeak;
        diagnostic.unconstrainedPeakRatio = computePeakRatio(smoothedSurface, NO_MARGIN, peakPixel, sigma).value_or(0.0);
        diagnostic.isOutsideMargin = std::max(std::abs(unconstrainedPeak.x), std::abs(unconstrainedPeak.y)) > strips.searchMargin;
        return diagnostic;
    }

    std::vector<Correspondence> AlgorithmClass::measureLocalPoints(const Overlap& overlap, const Measurement& globalMeasurement,
                                                                   const Parameters& parameters) {
        std::vector<Correspondence> points;
        for (const cv::Point2f& center : findCandidates(overlap, parameters))
            if (const auto point = measurePoint(overlap, center, globalMeasurement, parameters)) points.push_back(*point);
        return points;
    }

}
