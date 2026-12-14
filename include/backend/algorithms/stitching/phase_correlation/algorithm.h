// include/backend/algorithms/stitching/phase_correlation/algorithm.h
#pragma once

#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"

#include <optional>
#include <vector>

namespace PhaseCorrelationNs {

    // Étape 2 : calculs sur des images déjà préparées (gris float32, NaN = vide).
    // Contrôle du second pic (rapport pic / second pic, dans strips.ambiguityMargin) : le voisinage exclu autour du pic
    // fait PEAK_RADIUS = 10 px, réduit à la moitié de la marge ; s'il devient plus petit que smoothingSigma, le test
    // n'est pas fait (Measurement::ambiguityTestSkipped, rapport infini).
    class AlgorithmClass {

        public:
            // Première passe : translation globale par corrélation de phase sur les bandes. Vide si le pic est ambigu.
            static std::optional<Measurement> measureGlobalTranslation(const Strips& strips, const Parameters& parameters);

            // Deuxième passe : translation globale au 1/parameters.upsamplingFactor px sur la zone commune réelle
            // (PreparationClass::extractCommonArea). Vide si le pic entier est sur le bord de la marge : la translation
            // de la première passe était fausse de plus que la marge. Le rapport pic / second pic est mesuré dans la
            // marge du rail (Measurement::peakRatio) ; c'est l'appelant qui le compare à parameters.minimumPeakRatio.
            static std::optional<Measurement> refineGlobalTranslation(const Strips& commonArea, const Parameters& parameters);

            // À appeler quand measureGlobalTranslation a échoué : meilleur pic cherché sur toute la surface (sans la
            // marge du rail), pour savoir si la translation réelle est simplement hors de la marge. Précision au pixel.
            static Diagnostic diagnoseGlobalTranslation(const Strips& strips, const Parameters& parameters);

            // Points texturés de la zone commune, re-mesurés chacun par une corrélation de phase locale.
            static std::vector<Correspondence> measureLocalPoints(const Overlap& overlap, const Measurement& globalMeasurement,
                                                                  const Parameters& parameters);

    };

}
