# Migration : réorganisation du code (nov. 2026)

Ce document décrit ce qui a changé dans la branche `reformat-v3` par rapport à l'ancien `main`, et comment adapter une branche antérieure depuis que `reformat-v3` a été fusionnée dans `main`. La migration des algorithmes, faite ensuite, est décrite au [§12](#12-migration-des-algorithmes-branche-refactoralgorithms-conventions), les changements apportés depuis par les PR mergées du 04 au 06/11 au [§13](#13-depuis-la-migration-04-au-06112026), ceux du 09 au 15/11 au [§14](#14-du-09-au-15112026), ceux du 17 et du 18/11 au [§15](#15-les-17-et-18112026), l'issue #321 (corrélation de phase) au [§16](#16-corrélation-de-phase--coût-et-cas-limites-issue-321), l'issue #327 (positionnement robuste) au [§17](#17-positionnement-robuste-327-décembre-2026), et les évolutions récentes jusqu'au 12/12 au [§18](#18-évolutions-récentes-novembre--12-décembre-2026). Les règles à suivre pour le nouveau code sont dans `docs/CONVENTIONS.md`.

## Résumé

- `core/` est découpé en sous-dossiers par rôle, avec des fichiers en `snake_case` et un namespace par dossier.
- Les dossiers `Backend` et `Frontend` passent en minuscules ; les steps passent en `snake_case`.
- Les classes, variables et champs sont renommés en anglais, sans abréviation. Les classes de `core` reçoivent le suffixe `Class`.
- Le format JSON des scripts de pipeline et des checkpoints change (voir §4) : les anciens fichiers ne sont plus lisibles.
- La logique n'a pas changé, à trois exceptions (voir §8).
- Compilation complète et les 87 tests (`ctest`) : OK.

## 1. Dossiers et fichiers

| Avant | Après |
|---|---|
| `include/Backend`, `src/Backend` | `include/backend`, `src/backend` |
| `include/Frontend`, `src/Frontend` | `include/frontend`, `src/frontend` |
| `core/Config.h` | `core/config/pipeline_config.h` |
| `core/Types.h` | `core/data/algorithm_types.h` |
| `core/Tuile.h` / `.cpp` | `core/data/tile.h` / `.cpp` |
| `core/Step.h` / `.cpp` | `core/step/step.h` / `.cpp` |
| `core/DataStore.h` | `core/step/data_store.h` |
| `core/Pipeline.h` / `.cpp` | `core/pipeline/pipeline.h` / `.cpp` |
| `core/PipelineBuilder.h` / `.cpp` | `core/pipeline/pipeline_builder.h` / `.cpp` |
| `core/RunState.h` / `.cpp` | `core/pipeline/run_state.h` / `.cpp` |
| `core/Checkpoint.h` / `.cpp` | `core/checkpoint/checkpoint.h` / `.cpp` |
| `core/CheckpointTypes.h` / `.cpp` | `core/checkpoint/checkpoint_types.h` / `.cpp` |
| `core/PyramidalTiffWriter.h` / `.cpp` | `core/io/pyramidal_tiff_writer.h` / `.cpp` |
| `steps/GraphCutStep.*` | `steps/graph_cut_step.*` |
| `steps/ImportStep.*` | `steps/import_step.*` |
| `steps/PhaseCorrelationStep.*` | `steps/phase_correlation_step.*` |

Supprimés : `src/run_pipeline.cpp` (retiré aussi par `main`), `include/frontend/stub.cpp`, `src/frontend/ToDelete.cpp`.

Nouveau : `algorithms/legacy_type_aliases.h` (temporaire, voir §9 ; supprimé depuis par la migration des algorithmes, §12).

### Build (PR #67)

Les fichiers de `cmake/` passent en `snake_case` et les bibliothèques prennent le préfixe `kikirpa_` (l'exécutable reste `stitching`, nom provisoire) :

| Avant | Après |
|---|---|
| `cmake/Dependencies.cmake` | `cmake/dependencies_manager.cmake` |
| `cmake/Backend.cmake` | `cmake/backend.cmake` |
| `cmake/Frontend.cmake` | `cmake/frontend.cmake` |
| `cmake/Tests.cmake` | `cmake/tests_runner.cmake` |
| `cmake/Install.cmake` | `cmake/install.cmake` |
| `cmake/ClangTidy.cmake` | `cmake/clang_tidy.cmake` |
| cible `stitching_backend` | `kikirpa_backend` |
| cible `stitching_frontend` | `kikirpa_frontend` |

## 2. Namespaces

Le namespace `stitching` est remplacé par un namespace par dossier : `DataNs`, `ConfigNs`, `StepNs` (contrat d'un step), `PipelineNs`, `CheckpointNs`, `IONs`, `StepsNs` (steps concrets), `FrontendNs`. Les algorithmes sont restés dans `stitching::…` jusqu'à leur migration (§12), qui leur a donné aussi un namespace par dossier.

## 3. Classes et types renommés

| Avant | Après |
|---|---|
| `Step`, `DataStore`, `Pipeline`, `Checkpoint`, `Tuile` | `StepClass`, `DataStoreClass`, `PipelineClass`, `CheckpointClass`, `TileClass` |
| `ImportStep`, `GraphCutStep`, `PhaseCorrelationStep` | `ImportStepClass`, `GraphCutStepClass`, `PhaseCorrelationStepClass` (namespace `StepsNs`) |
| `Tiles` | `TileList` |
| `Niveau` | `Level` (`largeur`/`hauteur`/`blocsX`/`blocsY`/`gris` deviennent `width`/`height`/`blocksCountX`/`blocksCountY`/`greyscale`) |
| `RecouvrementReel` | `OverlapEstimate` (`translation`/`overlap`/`rapport` deviennent `translationBInA`/`overlapFraction`/`peakRatio`) |
| `Seamline::TileTerritory` | `DataNs::TileTerritory` (`tile_index` devient `tileIndex` ; l'alias `Seamline::TileTerritory` a été supprimé au §12) |
| `TAILLE_BLOC`, `NB_NIVEAUX` | `BLOCK_SIZE`, `LEVEL_COUNT` |

## 4. Format JSON (changement incompatible)

Configuration d'un step :

| Avant | Après |
|---|---|
| `Option { type, key, value }` | `StepParameter { valueType, name, value }` |
| `PipelineOption { type, key }` | `DataSlot { dataType, key }` |
| `Signature { pipelineOptions }` | supprimée |
| `StepConfig { name, options, pipelineOptions, signature }` | `StepConfig { name, parameters, inputs, outputs }` |

Exemple d'un paramètre : `{"type":"int","key":"nbPoints","value":10}` devient `{"valueType":"int","name":"nbPoints","value":10}`.

Champ `"run"` du script : `skip` devient `skipCompletedSteps`, `from` devient `startFromStep`, `checkpointDir` devient `checkpointDirectory`.

Checkpoints : le `manifest.json` utilise `parameters` (au lieu de `options`) et `dataType` (au lieu de `type`). Les fichiers de données changent de clés (`PairMatches` : `tileIdA`, `tileIdB`, `direction`, `pointsInA`, `pointsInB`, `confidenceScores`, `translationX`, `translationY` ; `Positions` : `tileId`, `rotationRadians` ; `Territories` : `tileIndex`). Les anciens checkpoints sont jugés périmés et les steps sont refaits.

Les noms des paramètres du step `phase-correlation` (`niveau`, `lissage`, `seuilRapport`, `marge`…) et ceux de `import` (`path`, `format`) n'ont pas changé. Ceux de `phase-correlation` ont été renommés plus tard (voir [§16](#16-corrélation-de-phase--coût-et-cas-limites-issue-321)).

## 5. API de `core`

| Avant | Après |
|---|---|
| `Step::config`, `getConfig()` | `configJson`, `getConfigJson()` |
| `Step::outputData`, `exportData()` | `result`, `getResult()` |
| `Step::data` | `dataStore` |
| `Step::option("x")` | `getParameter("x")` |
| `inputFingerprint()` | `externalInputsFingerprint()` |
| `DataStore::set(key, v)` | `add(key, v)` (erreur si la clé existe) ou `replace(key, v)` |
| `Pipeline::add(step)` | `PipelineClass::addStep(step)` |
| `Pipeline::getData()` | `getDataStore()` |
| `parseRunState(json)` | `RunState::fromJson(json)` |
| `registeredSteps()` | `getRegisteredStepNames()` |
| `Tuile::setVoisins`, `getNiveau`, `blocDe` | `TileClass::setNeighbours`, `getLevel`, `getBlockAt` (supprimé depuis, §19) |

Champs des types de `algorithm_types.h` :

| Type | Avant | Après |
|---|---|---|
| `Matches` | `pointsA`, `pointsB`, `scores`, `dx`, `dy` | `pointsInA`, `pointsInB`, `confidenceScores`, `translationX`, `translationY` |
| `PairMatches` | `idA`, `idB`, `dir`, `matches` | `tileIdA`, `tileIdB`, `direction`, `featureMatches` |
| `PairContext` | `dir`, `overlap`, `translation` | `direction`, `overlapFraction`, `estimatedTranslation` |
| `Alignment` | `transform`, `inliers` | `transformBToA`, `inlierMask` |
| `TilePositionData` | `tile_id`, `rotation` | `tileId`, `rotationRadians` |
| `TileImage` (supprimé depuis, §19) | `path`, `col`, `row`, `image` | `filePath`, `gridColumn`, `gridRow`, `pixels` |
| `Direction` | `LeftRight`, `BottomRight` (alias) | `Right`, `Bottom` |

## 6. Conventions appliquées

- Anglais partout dans le code ; commentaires en français.
- `camelCase` pour variables et fonctions ; plus d'abréviations ni de variables d'une lettre.
- Includes depuis `include/backend`, jamais de `"../"`, groupés et triés.
- Fonctions internes à un `.cpp` dans un `namespace { }` anonyme.
- Commentaires de `core/` et de `steps/` entièrement réécrits.

Détail dans `docs/CONVENTIONS.md`.

## 7. Dépendances

Aucune nouvelle dépendance. Le CMake de `main` est conservé ; seuls les chemins `src/backend` et `include/backend` ont été mis à jour.

## 8. Changements de comportement

Hors renommages :
1. `PipelineClass` n'a plus de destructeur par défaut explicite (il bloquait son déplacement et empêchait `buildPipeline` de la renvoyer).
2. `DataStoreClass::set` est remplacé par `add` (refuse un doublon) et `replace` (écrase). Les steps et les chargements de checkpoint utilisent `replace`, comme l'ancien `set`.
3. Un caractère parasite (`*`) dans `step.cpp` a été supprimé.

## 9. Ce qui reste à faire

- ~~Les algorithmes (`algorithms/`) utilisent encore `namespace stitching`, des noms français et `legacy_type_aliases.h`~~ : fait, voir §12.
- Les tests contiennent encore des noms internes français (`verifier`, `LARGEUR_TUILE`…) ; voir `docs/CONVENTIONS.md` §9.
- ~~Les pages des algorithmes (`docs/algorithms/`) citent encore plusieurs anciens noms~~ : mises à jour au §12.
- À vérifier : `TileClass` calcule les dimensions des niveaux par décalage (`>>`, arrondi à l'inférieur), alors que le TIFF est écrit avec `cv::resize` ; pour une dimension impaire, les deux peuvent différer d'un pixel.

## 10. Adapter une branche existante

Pour adapter une branche antérieure à `reformat-v3` :

1. Ramener `main` dans votre branche : `git fetch && git merge origin/main`.
2. Remplacer les anciens includes : `core/Types.h` devient `core/data/algorithm_types.h`, etc. (tableau du §1).
3. Qualifier les types avec leur namespace (`DataNs::Matches`, `StepNs::StepClass`…). `algorithms/legacy_type_aliases.h` n'existe plus (§12).
4. Renommer les champs, méthodes et clés JSON (§3 à §5).
5. Dans les `CMakeLists.txt` de vos tests, lier `kikirpa_backend` au lieu de `stitching_backend`, et déclarer un nouveau dossier de tests dans `cmake/tests_runner.cmake` (et non plus `cmake/Tests.cmake` ni `cmake/algorithms.cmake`). Voir §1, « Build ».
6. Si la branche touche aux algorithmes, appliquer aussi le §12.
7. Compiler (`cmake --build --preset windows-aqt`, ou `linux`, `macos`) et lancer `ctest --preset windows-aqt`. Le preset `windows-msvc` a été remplacé par `windows-aqt` (#59) : voir [BUILD.md](BUILD.md).

## 11. Vérification effectuée

Compilation complète depuis zéro (50 fichiers, 0 erreur, 0 avertissement) et 87 tests sur 87 réussis (MSVC 2022, OpenCV 4.10, libtiff 4.7, Qt 6.8).

## 12. Migration des algorithmes (branche `refactor/algorithms-conventions`)

Tous les algorithmes de `algorithms/` suivent maintenant `docs/CONVENTIONS.md` : fichiers en `snake_case`, noms anglais sans abréviation, un namespace par dossier, suffixe `Class` pour les classes, types partagés qualifiés (`DataNs::Matches`), fonctions et constantes internes dans un `namespace { }` anonyme du `.cpp`, commentaire de chemin en première ligne, includes groupés et triés. **`algorithms/legacy_type_aliases.h` est supprimé.**

Ce qui ne change pas :
- la logique et les résultats numériques (les 87 tests passent à l'identique) ;
- les noms des steps (`phase-correlation`, `graphcut`) et de leurs paramètres JSON (`niveau`, `lissage`, `marge`, `scale`…) ; ceux de `phase-correlation` ont été renommés plus tard ([§16](#16-corrélation-de-phase--coût-et-cas-limites-issue-321)) ;
- les clés JSON lues par SIFT, LightGlue, RANSAC et le vote, et les valeurs texte des options (voir [CONVENTIONS.md §9](CONVENTIONS.md#9-ce-qui-nest-pas-encore-migré)) ;
- les commentaires restent en français ; les messages des exceptions et des échecs passent en anglais (les tests qui cherchaient un mot du message ont été adaptés).

### Dossiers, fichiers et namespaces

| Avant | Après |
|---|---|
| `algorithms/stitching/FeatureMatcher.h` (`stitching::matching`) | `algorithms/stitching/feature_matcher.h` (`StitchingNs`) |
| `algorithms/stitching/correlation_phase/` (`stitching::matching`, `::correlation_phase`) | `algorithms/stitching/phase_correlation/` (`PhaseCorrelationNs`) |
| ↳ `CorrelationPhase.h`, `Types.h`, `Preparation.h`, `Algorithme.h`, `Sortie.h` | `phase_correlation_matcher.h`, `phase_correlation_types.h`, `preparation.h`, `algorithm.h`, `output.h` |
| `algorithms/stitching/recouvrement/EstimationRecouvrement.h` | `algorithms/stitching/overlap_estimation/overlap_estimator.h` (`OverlapEstimationNs`) |
| `algorithms/stitching/sift/SiftMatcher.h`, `SiftMatcherAlgorithm.h` | `algorithms/stitching/sift/sift_matcher.h`, `sift_matcher_algorithm.h` (`SiftNs`) |
| `algorithms/stitching/lightglue/LightGlueMatcher.h` | `algorithms/stitching/lightglue/lightglue_matcher.h` (`LightGlueNs`) |
| `algorithms/stitching/positioning/TilePositioner.h` (`stitching::positioning`) | `algorithms/stitching/positioning/tile_positioner.h` (`PositioningNs`), supprimé depuis (§19) |
| `algorithms/rejection/OutlierRejector.h` (`stitching::rejection`) | `algorithms/rejection/outlier_rejector.h` (`RejectionNs`) |
| `algorithms/rejection/ransac/Ransac{Algorithm,Preprocessor,Rejector,Types}.h` (`stitching::rejection::ransac`) | `algorithms/rejection/ransac/ransac_{algorithm,preprocessor,rejector,types}.h` (`RansacNs`) |
| `algorithms/egalisation/` (`stitching::egalisation`) | `algorithms/brightness_equalization/` (`BrightnessEqualizationNs`) |
| ↳ `Egalisation.h`, `Types.h`, `Preparation.h`, `Algorithme.h`, `Sortie.h` | `brightness_equalizer.h`, `brightness_equalization_types.h`, `preparation.h`, `algorithm.h`, `output.h` |
| `algorithms/seamline/dp_dijkstra/*.hpp` (`seamlib`) | `algorithms/seamline/dynamic_programming_dijkstra/*.h` (`DynamicProgrammingDijkstraNs`), mêmes noms de fichiers |
| `algorithms/seamline/dp_dijkstra/export.hpp` (macro `KIRK_API`) | supprimé (bibliothèque statique) |
| `algorithms/seamline/graphcut/` (`Seamline`) | `algorithms/seamline/graph_cut/` (`GraphCutNs`) |
| ↳ `GraphCutSeamFinder.h`, `ImagePretreatment.h` | `graph_cut_seam_finder.h`, `image_pretreatment.h` |
| `algorithms/legacy_type_aliases.h` | supprimé : écrire `DataNs::Matches`, `DataNs::OverlapEstimate`… |
| `tests/correlation_phase/test_correlation_phase.cpp` (cible `correlation_phase_tests`) | `tests/phase_correlation/test_phase_correlation.cpp` (`phase_correlation_tests`) |
| `tests/egalisation/test_egalisation.cpp` (cible `egalisation_tests`) | `tests/brightness_equalization/test_brightness_equalization.cpp` (`brightness_equalization_tests`) |
| `tests/seamline/test_maps.hpp` | `tests/seamline/test_maps.h` |
| `docs/algorithms/stitching/correlation_phase/CorrelationPhase.md` | `docs/algorithms/stitching/phase_correlation/PhaseCorrelation.md` |
| `docs/algorithms/stitching/recouvrement/EstimationRecouvrement.md` | `docs/algorithms/stitching/overlap_estimation/OverlapEstimation.md` |
| `docs/algorithms/egalisation/Egalisation.md` | `docs/algorithms/brightness_equalization/BrightnessEqualization.md` |

Les tests, dont le namespace était `stitching::tests`, sont dans un namespace anonyme. Les suites `CorrelationPhase.*` et `Egalisation.*` s'appellent `PhaseCorrelation.*` et `BrightnessEqualization.*`.

### Interfaces

| Avant | Après |
|---|---|
| `matching::FeatureMatcher::match(a, b, ctx, out)` | `StitchingNs::FeatureMatcherClass::match(imageA, imageB, context, matches)` |
| `rejection::OutlierRejector::estimate(matches, out)` | `RejectionNs::OutlierRejectorClass::estimate(matches, alignment)` |

### Corrélation de phase

| Avant | Après |
|---|---|
| `matching::CorrelationPhase` | `PhaseCorrelationNs::PhaseCorrelationMatcherClass` |
| `CorrelationPhase::Parametres`, `correlation_phase::Parametres` | `PhaseCorrelationNs::Parameters` |
| `raisonEchec()` | `getFailureReason()` |
| `Preparation`, `Algorithme`, `Sortie` | `PreparationClass`, `AlgorithmClass`, `OutputClass` |
| `PaireOrientee { A, B, extA, extB, position, inversee }` | `OrientedPair { imageA, imageB, outsideMaskA, outsideMaskB, direction, isSwapped }` |
| `Bandes { a, b, origine, marge }` | `Strips { stripA, stripB, origin, searchMargin }` |
| `Correlation { dy, dx, pic, surface, autorise }` | `Correlation { shiftY, shiftX, peakHeight, surface, allowedMask }` |
| `Diagnostic { rapportMarge, picLibre, rapportLibre, horsMarge }` | `Diagnostic { peakRatioInMargin, unconstrainedPeak, unconstrainedPeakRatio, isOutsideMargin }` |
| `Mesure { tx, ty, rapport }` | `Measurement { translationX, translationY, peakRatio }` |
| `Recouvrement { a, b, origineA, decalage, marge }` | `Overlap { regionA, regionB, originInA, roundedTranslation, borderMargin }` |
| `Correspondance { pointA, translation, confiance }` | `Correspondence { pointInA, localTranslation, confidence }` |
| `Preparation::verifierParametres`, `orienter`, `orienterTranslation`, `bandes`, `zoneCommune`, `recouvrement`, `valides`, `remplirVides` | `PreparationClass::validateParameters`, `orientPair`, `orientTranslation`, `extractNominalStrips`, `extractCommonArea`, `extractOverlap`, `computeValidMask`, `fillEmptyPixels` |
| `Algorithme::mesurerGlobal`, `affinerGlobal`, `diagnostiquerGlobal`, `raffiner` | `AlgorithmClass::measureGlobalTranslation`, `refineGlobalTranslation`, `diagnoseGlobalTranslation`, `measureLocalPoints` |
| `Sortie::construire`, `echecPaire`, `echecBandes`, `echecGlobal`, `echecZoneCommune`, `echecAffinage` | `OutputClass::buildMatches`, `describePairFailure`, `describeStripsFailure`, `describeGlobalFailure`, `describeCommonAreaFailure`, `describeRefinementFailure` |
| fonctions `private` (`correlationDePhase`, `spectreCroise`, `rapportPics`, `zoneExterieure`, `enGris`, `nombre`…) et constantes (`RAYON_PIC`, `MARGE_DEUXIEME_PASSE`…) | dans un namespace anonyme du `.cpp` : `correlatePhase`, `computeCrossSpectrum`, `computePeakRatio`, `computeOutsideMask`, `convertToGrey`, `formatNumber`… ; `PEAK_RADIUS`, `SECOND_PASS_MARGIN`… |

Champs de `Parameters` (le nom du paramètre du step `phase-correlation` ne changeait pas alors ; il a pris le nom du champ avec l'issue #321, voir [§16](#16-corrélation-de-phase--coût-et-cas-limites-issue-321)) :

| Avant (= paramètre du step) | Après |
|---|---|
| `lissage` | `smoothingSigma` |
| `seuilRapport` | `minimumPeakRatio` |
| `lissageLocal` | `localSmoothingSigma` |
| `ecartMax` | `maximumLocalDeviation` |
| `espacementMin` | `minimumPointSpacing` |
| `marge` | `railMargin` |
| `fractionValideMin` | `minimumValidFraction` |
| `nbPoints` | `maximumPointCount` |
| `fenetre` | `patchSize` |
| `facteurDft` | `upsamplingFactor` |

Step `phase-correlation` : `PhaseCorrelationInput::parametres` → `parameters`, `niveau` → `level` (le paramètre JSON restait `niveau` ; il est devenu `level` avec l'issue #321).

### Estimation du recouvrement

| Avant | Après |
|---|---|
| `matching::EstimationRecouvrement` | `OverlapEstimationNs::OverlapEstimatorClass` |
| `estimer(a, b, ctx)` → `RecouvrementReel` | `estimate(imageA, imageB, context)` → `DataNs::OverlapEstimate` |
| `raisonEchec()` | `getFailureReason()` |
| `zonesCommunes(a, b, translation)` | `computeCommonAreas(sizeA, sizeB, translation)` |

### SIFT et LightGlue

| Avant | Après |
|---|---|
| `matching::SiftMatcher` | `SiftNs::SiftMatcherClass` |
| `matching::runSiftMatching` | `SiftNs::runSiftMatching` |
| `matching::LightGlueMatcher` | `LightGlueNs::LightGlueMatcherClass` |
| `LightGlueMatcher::preprocessImage` (méthode privée) | `preprocessImage` (namespace anonyme) |
| `kMinConfidenceScore` | `MINIMUM_CONFIDENCE_SCORE` |

### Rejet des outliers

RANSAC a été supprimé ensuite par #63, et le vote a changé de dossier : voir [§13](#13-depuis-la-migration-04-au-06112026).

| Avant | Après |
|---|---|
| `rejection::RansacRejector`, `rejection::VoteRejector` | `RansacNs::RansacRejectorClass`, `RansacNs::VoteRejectorClass` |
| `ransac::RansacAlgorithm`, `ransac::RansacPreprocessor` | `RansacNs::RansacAlgorithmClass`, `RansacNs::RansacPreprocessorClass` |
| `RansacParameters { minMatches, reprojectionThreshold, maxIters, confidence, refineIters, minInliers }` | `RansacParameters { minimumMatchCount, reprojectionThreshold, maximumIterationCount, confidence, refinementIterationCount, minimumInlierCount }` |
| `RansacOutput { transform, inliers, inlierCount }` | `RansacOutput { transformBToA, inlierMask, inlierCount }` |
| `makeParameters`, `RansacPreprocessor::isFinite` | `readParameters`, `isFinitePoint` (namespace anonyme) |

### Positionnement absolu

| Avant | Après |
|---|---|
| `positioning::computeTilePositions(tile_paths, settings, positions, log)` | `PositioningNs::computeTilePositions(tilePaths, settings, positions, log)`, supprimé depuis (§19) |
| `PositioningSettings { overlap, matcher, rejector, matcherParams, rejectorParams }` | `PositioningSettings { overlapFraction, matcherName, rejectorName, matcherParameters, rejectorParameters }` |

### Égalisation de luminosité

| Avant | Après |
|---|---|
| `egalisation::Egalisation` | `BrightnessEqualizationNs::BrightnessEqualizerClass` |
| `reduire`, `estimer`, `raisonEchec`, `corriger`, `pairesDepuisPositions` | `reduceTile`, `estimate`, `getFailureReason`, `correctTile`, `buildPairsFromPositions` |
| `Methode::GainGlobal`, `Methode::GainEtChamp` | `CorrectionMethod::GlobalGain`, `CorrectionMethod::GainAndField` |
| `Parametres { reduction, flou, marge, seuilBas, seuilHaut, iterations, huber, poidsJauge }` | `Parameters { reductionFactor, blurSigma, borderMargin, lowThreshold, highThreshold, iterationCount, huberThreshold, gaugeWeight }` |
| `TuileReduite { lum, pleine }` | `ReducedTile { luminance, fullSize }` |
| `PaireVoisine { a, b, translation }` | `NeighbourPair { tileIndexA, tileIndexB, translation }` |
| `Echantillons { a, b, r2a, r2b, d }` | `PairSamples { tileIndexA, tileIndexB, squaredRadiiA, squaredRadiiB, logDifferences }` |
| `Solution { logGains, c }` | `Solution { logGains, fieldStrength }` |
| `Bilan { ecartMoyen, variationBF, rmsResidu, residuMedian }` | `QualityReport { meanDifference, lowFrequencyVariation, residualRms, medianResidual }` |
| `Resultat { gainsA, gainsB, c, tuilesIsolees, pairesVides, nbEchantillons, avant, apresA, apresB, gain(), champ() }` | `EqualizationResult { gainsA, gainsB, fieldStrength, isolatedTiles, emptyPairs, sampleCount, before, afterA, afterB, getGain(), getFieldStrength() }` |
| `Preparation::verifierParametres`, `reduire`, `depuisReduite`, `verifierEntrees`, `luminance`, `valeurMax` | `PreparationClass::validateParameters`, `reduceTile`, `prepareReducedTile`, `validateInputs`, `computeLuminance`, `maximumValueOfDepth` |
| `Algorithme::echantillons`, `resoudre`, `residus`, `mesurer`, `corrigerReduite` | `AlgorithmClass::collectSamples`, `solveGains`, `computeResiduals`, `measureOverlaps`, `correctReducedLuminance` |
| `Sortie::corriger`, `rapport`, `echecSansEchantillon` | `OutputClass::correctTile`, `buildReport`, `describeNoSampleFailure` |

### Seamline DP / Dijkstra (ancien `seamlib`)

| Avant | Après |
|---|---|
| `seamlib::SeamFinder::compute(left, right)` | `DynamicProgrammingDijkstraNs::SeamFinderClass::computeSeam(overlapLeft, overlapRight)` |
| `SeamFinder::cost_function`, `params`, `method`, `corridor_radius` | `costFunction`, `parameters`, `method`, `corridorRadius` |
| `Method { DP, Dijkstra8, DPDijkstraLocal }` | `SolverMethod { DynamicProgramming, Dijkstra8, DynamicProgrammingDijkstraLocal }` |
| `CostFunction::LocalNorm` | `CostFunction::LocalNormalization` |
| `CostMapParams { w_color, normalization, color_norm, treatment, recall, lam }` | `CostMapParameters { colorWeight, normalization, colorNorm, treatment, recall, recallWeight }` |
| `CostMaps { e_color, e_gradient, treated }` | `CostMaps { colorTerm, gradientTerm, treated }` |
| `Gradients { Gx, Gy, magnitude }` | `Gradients { gradientX, gradientY, magnitude }` |
| `PathResult { path, objective, expanded, pushes, max_heap, settled }` | `PathResult { path, objective, expandedCount, pushCount, maximumHeapSize, settledMask }` |
| `SolveResult { …, wall_s, expanded, pushes, max_heap, cells, corridor_ratio, seed_s, refine_s, mem_est_mb }` | `SolveResult { …, wallSeconds, expandedCount, pushCount, maximumHeapSize, cellCount, corridorRatio, seedSeconds, refineSeconds, estimatedMemoryMegabytes }` |
| `EdgeCost { cost, overlap_px, scale }` | `EdgeCost { cost, overlapPixels, scale }` |
| `SeamGrid { n_rows, n_cols, edges, n_edges(), n_junctions() }` | `SeamGrid { rowCount, columnCount, edges, getEdgeCount(), getJunctionCount() }` |
| `Junction { u, v, score, score_map, time_s }` | `Junction { normalizedRow, normalizedColumn, score, scoreMap, timeSeconds }` |
| `JunctionSet { method, points, total_time_s }` | `JunctionSet { method, points, totalTimeSeconds }` |
| `Endpoints::start_ptr()`, `goal_ptr()` | `Endpoints::getStartPointer()`, `getGoalPointer()` |
| `compute_cost`, `cost_function_name`, `cost_function_from_name`, `all_cost_functions` | `computeCost`, `getCostFunctionName`, `parseCostFunctionName`, `getAllCostFunctions` |
| `cost_color_gradient`, `cost_color_only`, `cost_gradient_only`, `cost_grain_robust`, `cost_local_norm`, `cost_highlight_penalty`, `cost_center_prior` | `computeColorGradientCost`, `computeColorOnlyCost`, `computeGradientOnlyCost`, `computeGrainRobustCost`, `computeLocalNormalizationCost`, `computeHighlightPenaltyCost`, `computeCenterPriorCost` |
| `gradient`, `gradient_magnitude`, `minmax`, `mad_calculator`, `percentile`, `gray_raw`, `compute_cost_maps` | `computeGradients`, `computeGradientMagnitude`, `normalizeMinMax`, `computeMedianAbsoluteDeviation`, `normalizeByPercentile`, `convertToRawGrey`, `computeCostMaps` |
| `edge_weight`, `dp_constrained`, `dp_distance_top` | `computeEdgeWeight`, `findDynamicProgrammingPath`, `computeDynamicProgrammingDistanceFromTop` |
| `dijkstra_path`, `dijkstra_distance_map`, `corridor_mask_from_path`, `hybrid_corridor`, `dp_dijkstra_local` | `findDijkstraPath`, `computeDijkstraDistanceMap`, `buildCorridorMask`, `buildHybridCorridor`, `findDynamicProgrammingDijkstraLocalPath` |
| `method_name`, `method_from_name`, `all_methods`, `path_objective`, `estimate_solver_memory_mb`, `solve_edge` | `getMethodName`, `parseMethodName`, `getAllMethods`, `computePathObjective`, `estimateSolverMemoryMegabytes`, `solveEdge` |
| `edge_key`, `directional_dist`, `choose_junction_point`, `choose_all_junctions`, `edge_endpoints`, `solve_global_network`, `draw_seam_network` | `buildEdgeKey`, `computeDirectionalDistance`, `chooseJunctionPoint`, `chooseAllJunctions`, `computeEdgeEndpoints`, `solveGlobalNetwork`, `drawSeamNetwork` |

Les valeurs texte (`"noise"`, `"percentile"`, `"manhattan"`, `"euclidian"`, `"sigmoid"`, `"caped"`, `"color_gradient"`, `"local_norm"`, `"DP"`, `"Dijkstra-8"`, `"DP+Dijkstra-local"`, `"top"`, `"bottom"`, clés `"H_r_c"` / `"V_r_c"`) ne changent pas.

### Seamline GraphCut (ancien `Seamline`)

| Avant | Après |
|---|---|
| `Seamline::GraphCut` | `GraphCutNs::GraphCutSeamFinderClass` |
| `Seamline::ImagePretreatment` | `GraphCutNs::ImagePretreatmentClass` |
| `ImagePretreatment::read16` | `ImagePretreatmentClass::read16Bit` |
| `Seamline::TileTerritory`, `Seamline::TilePositionData` (alias) | supprimés : `DataNs::TileTerritory`, `DataNs::TilePositionData` |
| `GraphCut::fallbackPixels` | `GraphCutSeamFinderClass::fallbackPixelCount` |
| `SeamCheck { exactTiling, differentPixels, overlapPixels, gapPixels, fallbackPixels, polygons, holes, vertices }` | `SeamCheck { isExactTiling, differentPixelCount, overlapPixelCount, gapPixelCount, fallbackPixelCount, polygonCount, holeCount, vertexCount }` |
| paramètres `tile_paths`, `tile_sizes`, `original_corners`, `corners_small`, `masks_umat_small`, `final_mosaic`, `index_matrix`, `num_tiles` | `tilePaths`, `tileSizes`, `originalCorners`, `smallCorners`, `smallMasks`, `finalMosaic`, `tileIndexMap`, `tileCount` |

### Adapter une branche qui touche aux algorithmes

1. `git fetch && git merge origin/main`.
2. Remplacer les includes et les noms d'après les tableaux ci-dessus. Plus d'`#include "algorithms/legacy_type_aliases.h"` : qualifier les types partagés (`DataNs::Matches`, `DataNs::PairContext`…) et déclarer `using Json = nlohmann::json;` dans son propre namespace si besoin.
3. Dans les `CMakeLists.txt` de tests, `tests/correlation_phase` et `tests/egalisation` deviennent `tests/phase_correlation` et `tests/brightness_equalization`.
4. Compiler et lancer `ctest`. Une branche qui touche LightGlue doit être compilée avec ONNX Runtime (depuis #27, CMake le télécharge et la CI le compile : voir §13).

## 13. Depuis la migration (04 au 06/11/2026)

Les PR mergées après #76 n'ont pas fait de réorganisation d'ensemble, mais certaines suppriment ou déplacent du code. Une branche partie de `main` avant le 04/11 doit en tenir compte.

### Rejet des outliers (#63)

| Avant | Après |
|---|---|
| `algorithms/rejection/ransac/ransac_{algorithm,preprocessor,rejector,types}.h` (`RansacNs`) | **supprimés** : RANSAC n'existe plus |
| `RansacNs::VoteRejectorClass` (dans `ransac_rejector.h`) | `Vote2DNs::VoteRejectorClass` dans `algorithms/rejection/vote_2d/vote_rejector.h`, avec les alias `RejectionNs::VoteRejectorClass` et `RejectionNs::VoteRejector` |
| — | `VoteRejectorClass::filterMatches`, `filterPairMatches`, `toEqualizationJson` (supprimé depuis, §19) |
| `PositioningSettings::rejectorName = "ransac"` | valeurs acceptées : `"vote"` (par défaut) ou `"vote_2d"` |

### Positionnement (#77)

| Avant | Après |
|---|---|
| `solvePositions` (namespace anonyme de `tile_positioner.cpp`) | `PositioningNs::solveRelativePositions(tileCount, offsets, …)` dans `algorithms/stitching/positioning/position_solver.h`, partagé par `computeTilePositions` (supprimé depuis, §19) et le step `absolute-pos` |

### Steps et types ajoutés (#27, #32, #77, #80)

- Registre : `sift`, `lightglue`, `absolute-pos` et `intensity-correction` s'ajoutent à `import`, `phase-correlation` et `graphcut`. ~~Un nouveau step doit aussi augmenter `REGISTERED_STEP_COUNT` dans `tests/core/test_pipeline.cpp` (7 au 07/11).~~ Depuis le 15/11, ce compteur est remplacé par une liste de noms (voir §14).
- Code commun aux steps d'appariement : `steps/matching_step_utils.h` (`collectPairs`, `readImage`, `restoreCoordinates`…).
- ~~`DataNs::IntensityCorrection` est dans `core/data/intensity_correction.h`~~ : depuis la PR #72, qui remplace la version de #80, il est de nouveau dans **`algorithm_types.h`**, et sa sérialisation est dans `pipelineTypes()` (`checkpoint_types.cpp`). `core/data/intensity_correction.h` et `core/checkpoint/intensity_correction_checkpoint.{h,cpp}` sont supprimés : une branche qui les inclut doit inclure `core/data/algorithm_types.h`. La PR #72 ajoute aussi le step `dynamic-programming-dijkstra` et le type `Seamlines` ; `REGISTERED_STEP_COUNT` passe à 8.

### Seamline DP / Dijkstra (#66, #68)

| Avant | Après |
|---|---|
| `corridorRadius = 18` écrit en dur (`solveEdge`, `SeamFinderClass`) | constante `DEFAULT_CORRIDOR_RADIUS` (`solver.h`), même valeur |
| `enum class SolverMethod` | `enum class SolverMethod : std::uint8_t` |

Le comportement de `solveEdge` ne change pas : le corps est seulement découpé en fonctions internes.

### Mémoire (#93)

Nouveau dossier `core/memory/` (`MemoryNs::MemoryScopeClass`). Il n'écrit plus rien sur la console : les mesures vont seulement dans le JSON passé au constructeur.

### Build (#27, #89)

- ONNX Runtime est **téléchargé à la configuration sous Windows** s'il n'est pas fourni (`-DONNXRUNTIME_ROOT`, requis sur Linux/macOS) : LightGlue est toujours compilé, y compris par la CI. Le modèle du test `lightglue_model` est aussi téléchargé (`-DLIGHTGLUE_TEST_MODEL` pour en fournir un).
- Sous Windows, tout nouvel exécutable de test lié à `kikirpa_backend` appelle `kikirpa_copy_onnxruntime_dlls(<cible>)` dans son `CMakeLists.txt`.
- La CI compile aussi sous Windows (MSVC, `build-test-windows.yml`).

## 14. Du 09 au 15/11/2026

Une vingtaine de PR mergées, dont cinq changent des noms, des fichiers ou des contrats. Une branche partie de `main` avant le 15/11 doit en tenir compte, et **sa CI doit être relancée après mise à jour** : une CI verte antérieure au 15/11 ne dit rien de l'état actuel.

### Fichiers supprimés ou déplacés

| Avant | Après |
|---|---|
| `include/backend/core/data/intensity_correction.h` | **supprimé** (#72) : `DataNs::IntensityCorrection` est dans `core/data/algorithm_types.h` |
| `core/checkpoint/intensity_correction_checkpoint.{h,cpp}` | **supprimés** (#72) : la sérialisation est dans `pipelineTypes()` (`checkpoint_types.cpp`) |
| calcul des coins de la mosaïque dans `image_pretreatment.cpp` (`toMosaicCorners`, origine `floor(min)`) | `DataNs::computeMosaicCorners` dans `core/data/mosaic_corners.h` (#119), partagé par `graphcut` et `fusion`. L'origine n'est plus arrondie vers le bas : la tuile la plus à gauche tombe en 0, plus de colonne 0 vide |

### Nouveaux fichiers de `core/` à connaître

| Fichier | PR | À utiliser pour… |
|---|---|---|
| `core/io/tiled_tiff_writer.h` (`IONs::TiledTiffWriterClass`) | #118 | écrire une grande image bloc par bloc, sans l'avoir entière en mémoire |
| `core/io/file_fingerprint.h` (`IONs::computeFileFingerprint`) | #118 | l'empreinte d'un fichier produit, dans `externalInputsFingerprint()` |
| `core/io/file_replacement.h` (`IONs::replaceFile`, `copyFileReplacing`, supprimé depuis, §19) | #118 | écrire sous un nom temporaire puis remplacer |
| `core/io/unicode_path.h` (`IONs::pathFromUtf8`, `pathToUtf8`, `openTiff`, `readImage`, `writeImage`) | #103 | **tout** chemin de fichier (voir plus bas) |
| `core/data/pair_residual.h` (`DataNs::PairResidual`) | #100 | les résidus par paire d'`absolute-pos` |
| `core/data/verification_report.h`, `core/checkpoint/final_verification_checkpoint.h` | #116 | le rapport de `final-verification` |
| `core/data/mosaic_corners.h` | #119 | le repère de la mosaïque |

### Nommage des tuiles (#86)

| Avant | Après |
|---|---|
| fichiers `..._rLL_cCC.tif` exigés par `absolute-pos` et `graphcut` | fichiers `..._C<colonne>_R<ligne>.tif` (ou `.tiff`), le format par défaut d'`import` (`img_C(\d+)_R(\d+)\.tif`) |
| `ImagePretreatmentClass::parseTileName` lisait `_rLL_cCC` | il lit `_C<colonne>_R<ligne>` ; l'**identifiant interne reste `rLL_cCC`** (`TilePositionData::tileId`) |

Les tests qui fabriquent des tuiles `tile_r00_c01.tif` doivent passer au format `_C_R`. Depuis #149 (§15), l'identifiant `rLL_cCC` a disparu du pipeline et le nom des fichiers n'est plus exigé.

### Assemblage et export (#102, #118, #119)

| Avant | Après |
|---|---|
| `export` lisait `compositeBlocks` (`DataNs::CompositeBlockList`, blocs en mémoire dans le DataStore) | `export` lit `mosaic` (`DataNs::Mosaic` : chemins de trois TIFF tuilés et `canvasSize`) et copie `mosaic_image.tif` vers `<outputDirectory>/mosaic.tif` (#118) |
| `CompositeBlockList` dans le DataStore | **supprimé** : `DataNs::CompositeBlock` reste, mais seulement comme bloc en mémoire le temps de l'écrire (`fusion`) |
| aucun producteur de mosaïque | step `fusion` (#119), sortie `mosaic`, fichiers dans `<cacheDirectory>/mosaic/` (ou `<Documents>/Polyptik/.cache/_default/mosaic/` par défaut) |

Une branche qui produit ou lit des `CompositeBlocks` (par exemple l'ancienne #133, ou #69) doit repartir de `main`.

### Steps ajoutés

| Step | PR | Entrées → sorties |
|---|---|---|
| `dynamic-programming-dijkstra` | #72 | `tiles`, `positions`, `intensityCorrection` → `seamlines` (et `territories` depuis #137, §15) |
| `export` | #102, puis #118 | `mosaic` → `mosaic.tif` |
| `vote-2d` | #111 | `matches` → `matches` |
| `final-verification` | #116 | chemins → `verificationReport` |
| `overlap-estimation` | #127 (le step s'appelait `recouvrement` dans la PR) | `tiles` → `overlapEstimates` |
| `fusion` | #119 | `tiles`, `positions`, `territories` (+ `intensityCorrection`) → `mosaic` |

`absolute-pos` publie en plus `pairResiduals` (#100).

### Liste des steps attendus (15/11)

| Avant | Après |
|---|---|
| `constexpr std::size_t REGISTERED_STEP_COUNT = …;` dans `tests/core/test_pipeline.cpp`, à augmenter pour chaque nouveau step | liste `attendus` de `testerRegistre()` : y **écrire le nom** du nouveau step. Le test affiche le step en trop ou manquant |

Raison : deux PR qui ajoutaient chacune un step faisaient passer le compteur à la même valeur, sans conflit git, et `main` cassait avec deux CI vertes. Avec la liste, elles touchent la même ligne : le conflit est visible.

### Chemins de fichiers (#103)

Règle : [CONVENTIONS.md §8](CONVENTIONS.md#8-structure-du-code), « Chemins ». Toute chaîne de chemin est en UTF-8 ; un chemin non ASCII (« œuvre_été ») casse sinon sous Windows.

| Avant | Après |
|---|---|
| `fs::path p = someString;` / `fs::u8path(s)` | `IONs::pathFromUtf8(s)` |
| `path.string()` dans un message ou un JSON | `IONs::pathToUtf8(path)` |
| `TIFFOpen(path.string().c_str(), mode)` | `IONs::openTiff(path, mode)` |
| `cv::imread(path.string(), flags)` / `cv::imwrite` | `IONs::readImage(path, flags)` / `IONs::writeImage(path, image)` |
| Qt : `fs::path(qString.toStdString())` | `IONs::pathFromUtf8(qString.toStdString())` (`toStdString` donne de l'UTF-8) |

### Ligne de commande (#103)

`src/main.cpp` n'ouvre plus seulement la fenêtre : `stitching --pipeline <script.json> [--resume]` exécute un script (codes de sortie 0 à 3, voir `docs/core/Pipeline.md`). Le format du script n'a pas changé.

### Frontend (#91, #104, #109, #114, #131, puis #132 le 17/11)

Les maquettes des branches `fr-rahim`, `Valerie`, `frontendMathias` ont été reprises dans `src/frontend/` et `include/frontend/`, compilées dans `kikirpa_frontend`. #132 remplace `SimulationRunner` (`simulationrunner.{h,cpp}`, **supprimés**) par `PipelineRunnerClass` (`pipeline_runner.h`) et `PipelineWorkerClass` (`pipeline_worker.h`), qui exécutent le vrai pipeline dans un `QThread`. Une branche frontend partie de l'une de ces anciennes branches doit repartir de `main` : `mainwindow.*`, `assembly_tab.*` et `artworkcanvas.*` ont beaucoup changé.

### Build (#106, #113, #130, et le 15/11)

- OpenCV 4 est imposé par `find_package` (#106).
- `scripts/demarrer.py` et `docs/DEMARRER.md` installent et configurent un poste (#113, #130).
- Le doublon de `tests/seamline/CMakeLists.txt` qui empêchait la configuration avec CMake 4.4 (celui de CLion) est retiré (15/11, `c647057`). Effacer son dossier de build si la configuration échouait avant.

## 15. Les 17 et 18/11/2026

PR mergées : #149 et #151 (17/11), #152, #145, #137 et #150 (18/11). Une branche partie d'avant #149 doit surtout reprendre le changement d'identifiant de tuile.

### Identifiant et case des tuiles (#149)

| Avant | Après |
|---|---|
| `TilePositionData::tileId` : texte `"rLL_cCC"` | `int tileId` = `TileClass::getId()`, comme `PairMatches` et `Seamline` |
| trois identifiants (`getId()`, `rLL_cCC`, indice dans `tiles`) | un seul identifiant, `TileClass::getId()` = rang de la tuile ligne par ligne, puis colonne par colonne, calculé par `import`. L'**indice** dans `tiles` reste utilisé par `TileTerritory::tileIndex` et `IntensityCorrection::tileGains` |
| ligne et colonne relues dans le nom du fichier par `absolute-pos`, `graphcut` et `fusion` (`parseTileName`) | `TileClass::getGridRow()` / `getGridColumn()`, fixées par `import` (`setGridPosition`). `parseTileName` ne servait plus qu'au code mort `computeTilePositions` ; tous deux supprimés depuis (§19) |
| fichiers `..._C<colonne>_R<ligne>.tif` exigés (#86) | noms libres : liste `tiles` d'`import` (`{ file, row, column }`, sans `id`), ou `format` |
| TIFF pyramidal `<nom>_pyramid.tif` | `<nom>_<empreinte du chemin>_pyramid.tif` dans `<cacheDirectory>/pyramids/` : deux images de même nom (`a.tif`, `a.tiff`) ne s'écrasent plus |

Un test qui fabriquait des positions avec `tileId = "r00_c01"` doit passer à l'entier de la tuile ; un test qui comptait sur le nom `_C_R` pour placer les tuiles peut garder ce nom (`format` reste le défaut d'`import`) ou donner la liste `tiles`.

### Placement sans nom de fichier (#151)

| Avant | Après |
|---|---|
| sans liste `tiles`, au moins un nom devait correspondre à `format`, sinon `no file matching` | si aucun nom ne correspond, les TIFF du dossier, triés par nom, remplissent la grille ligne par ligne sur `columns` colonnes (nouveau paramètre `int` d'`import`, 0 = non donné) |
| — | `import` indique d'où viennent les cases : `getResult()["placement"]` = `list`, `fileName` ou `nameOrder` |

### Territoires de `dynamic-programming-dijkstra` (#137)

| Avant | Après |
|---|---|
| sortie `seamlines` seulement, lue par aucun step | sorties `seamlines` **et** `territories` (`vector<DataNs::TileTerritory>`) : `dynamic-programming-dijkstra` peut remplacer `graphcut` devant `fusion` |
| positions supposées dans l'ordre de `tiles` | positions rangées par `tileId` (`DynamicProgrammingDijkstraNs::orderTilePositions`) ; une position manquante ou en double fait échouer le step |
| — | nouveau module `algorithms/seamline/dynamic_programming_dijkstra/territory_builder.{h,cpp}` (`buildTerritories`) et test `tests/seamline/test_territory_builder.cpp` |

Les territoires de ce step sont découpés par blocs de `BLOCK_SIZE` : un territoire y compte plusieurs polygones adjacents. Le réseau global des jonctions (`junctions.h`) est branché dans `dynamic-programming-dijkstra`.

### GraphCut et interface (#150, #152)

| Avant | Après |
|---|---|
| `GraphCutInput::scale = 1` (défaut du paramètre `scale` de `graphcut`) | `scale = StepsNs::DEFAULT_GRAPH_CUT_SCALE` (0,25). Un script qui veut la pleine résolution doit écrire `scale` = 1 |
| aperçu de l'export étiré au rectangle de la vue, pourcentage de zoom affiché | aperçu réduit à son ratio et centré (`ArtworkCanvas::paintEvent`), sans pourcentage de zoom |
| panneaux du bas et de droite bloqués par leur taille minimale sur petit écran | redimensionnables (#152 : `kMinimumHeight` de `artworkcanvas.cpp` passe de 260 à 120, `right_panel`, `workspace_ui`) |

### Build (18/11)

- La CI Windows installe une version figée d'aqt (`build-test-windows.yml`, `b9d1839`).

## 16. Corrélation de phase : coût et cas limites (issue #321)

Le step `phase-correlation` est environ deux fois plus rapide (paire 4000 × 3000 : 1,5 s → 0,74 s), et quelques cas limites sont corrigés. Détail dans [PhaseCorrelation.md](algorithms/stitching/phase_correlation/PhaseCorrelation.md) et [PhaseCorrelationStep.md](steps/PhaseCorrelationStep.md).

### Paramètres et résultat du step `phase-correlation`

Les paramètres prennent le nom du champ C++ qu'ils remplissent. **Les anciens noms sont encore lus** : `PhaseCorrelationStepClass::importConfig` (surcharge de `StepClass::importConfig`, déjà virtuelle) les renomme avant la lecture. Un script ou un projet enregistré s'ouvre donc toujours ; il est réécrit avec les nouveaux noms.

| Avant | Après |
|---|---|
| `niveau` | `level` |
| `lissage` | `smoothingSigma` |
| `seuilRapport` | `minimumPeakRatio` |
| `lissageLocal` | `localSmoothingSigma` |
| `ecartMax` | `maximumLocalDeviation` |
| `espacementMin` | `minimumPointSpacing` |
| `marge` | `railMargin` |
| `fractionValideMin` | `minimumValidFraction` |
| `nbPoints` | `maximumPointCount` |
| `fenetre` | `patchSize` |
| `facteurDft` | `upsamplingFactor` |
| `nccMin`, `dispersionMax`, `autosimMax` | inchangés |

| Avant | Après |
|---|---|
| clé de résultat `niveau` | `level` |
| `upsamplingFactor` (`facteurDft`) = 100 par défaut | 10 (`PhaseCorrelationNs::DEFAULT_UPSAMPLING_FACTOR`), affiné par une parabole entre deux points de la grille : même précision qu'au facteur 100 (≤ 0,003 px sur des paires synthétiques) |
| — | `confidence[i].ambiguityTestSkipped` = `true`, présent seulement quand le test du second pic n'a pas pu être fait : rayon du voisinage exclu trop petit, min(10, ⌊marge / 2⌋) < max(1, `smoothingSigma`) (marge du rail sous 6 px par défaut ; toujours si `smoothingSigma` > 10, le rayon ne dépassant jamais 10 px) |
| message « Increase the rail margin (Parameters::railMargin, 'marge' in the step, >= N px) » | « Increase the rail margin (railMargin >= N px) » |

**Reprise** : le checkpoint du step, enregistré avec les anciens noms, est jugé périmé une fois et refait. Un projet enregistré avant porte `facteurDft` = 100 (l'ancien défaut, écrit dans le script) : cette valeur est relue comme le nouveau défaut, 10. Une autre valeur de `facteurDft`, ou `upsamplingFactor` = 100 sous son nouveau nom, est gardée. Une fois le script réenregistré avec les nouveaux noms, un exécutable d'avant cette PR ne peut plus l'ouvrir (noms de paramètres inconnus) : garder une copie du script d'avant pour revenir en arrière. Le checkpoint `overlap-estimation` déjà fait n'est pas invalidé (ses paramètres n'ont pas changé), alors que sa mesure, faite avec la même préparation et la même corrélation que `phase-correlation`, a changé ici (saturation, tuiles de tailles différentes, float32) : pour en profiter, reprendre depuis ce step.

### API de la corrélation de phase

| Avant | Après |
|---|---|
| `Correlation::peakHeight` | `Correlation::peakPixel` (position entière du pic sur la surface lissée) |
| — | `Strips::ambiguityMargin` : marge du rail, où le second pic est cherché dans les deux passes |
| `Measurement::peakRatio` NaN après la deuxième passe | rapport mesuré dans les deux passes ; infini si le test n'a pas pu être fait, et `Measurement::ambiguityTestSkipped` = `true` |
| — | `OutputClass::describeAmbiguousRefinement(peakRatio, parameters)` : échec de la deuxième passe sur un pic ambigu |
| — | `PhaseCorrelationMatcherClass::isAmbiguityTestSkipped()` ; `PairConfidence::ambiguityTestSkipped` dans le step |
| `PhaseCorrelationStepClass::selfSimilarity(imageA, direction, overlap, margin)` : bande nominale de A | `selfSimilarity(imageA, sizeB, direction, translation, margin)` : zone commune réelle de A (B de taille `sizeB`) à la translation mesurée, réduite de moitié ; NaN si la zone n'a aucun pixel non noir |
| `PhaseCorrelationStepClass::checkConfidence(matches, imageA, context)` | `checkConfidence(matches, imageA, sizeB, context)` : la zone commune (auto-similarité, « aucun point fiable ») tient compte de la taille de B |
| `maximumValueOfDepth` (interne à `preparation.cpp`) | supprimée : remplacée par le plafond du capteur, déduit de la tuile entière (`OrientedPair::clippingCeilingA`, `clippingCeilingB` ; voir la ligne « saturation ») |
| tuiles de tailles différentes refusées (`describePairFailure`) | acceptées : bandes nominales prises sur la taille commune, épaisseur en part de A (comme le recouvrement mesuré) bornée à la plus petite tuile |
| corrélation en float64, à la taille des images | float32 (`CV_32F`), images recadrées (coin haut-gauche) à la plus grande taille rapide pour la DFT |
| saturation : gris ≥ 99,8 % du maximum du type (65 535 en 16 bits) | gris ≥ 99,8 % du plafond du capteur (255, 1023, 4095, 16383 ou 65535 : le premier au moins égal à la valeur la plus claire de la tuile entière, tous canaux ; 1 en flottant), en plages d'au moins 3 × 3 px. Limite : une tuile 16 bits dont aucun pixel ne dépasse 4095 est prise pour du 12 bits |
| épaisseur de bande tronquée (`static_cast<int>`) | arrondie (`std::lround`) |
| checkpoint `overlapEstimates` : un `peakRatio` infini, écrit `null` par nlohmann::json, faisait échouer la relecture | relu comme infini (`loadOverlapEstimates`) ; possible dès que le test du second pic d'`overlap-estimation` est sauté (min(10, ⌊marge / 2⌋) < max(1, `smoothingSigma`)) |

### Tests

`test_phase_correlation` : la tolérance sur la translation reste 0,05 px. Le cas « tailles différentes → `false` » est retiré. Nouveaux tests : `PrecisionSousPixel` (≤ 0,01 px au facteur 10), `TaillesDifferentes`, `PetiteMarge`, `Saturation12Bits`, `PlafondSaturation`, `SecondPicDeuxiemePasse`, `PlafondTuileEntiere`, `EpaisseurBandeNominale`. `test_phase_correlation_confidence` : `StepReportsSkippedAmbiguityTest`, `OldFrenchParameterNamesAreStillRead`, `OldDefaultUpsamplingFactorBecomesNewDefault`, `SelfSimilarityUsesTheSizeOfB`, `SelfSimilarityOfEmptyTinyAreaIsNan`, `NoPointInNarrowBIsKeptUnverified`. `test_pipeline_results` : `SkippedAmbiguityTestIsMentioned` (l'interface signale le test du second pic non fait). Les tests qui écrivaient `niveau`, `marge` ou `nbPoints` (`test_project_setup`, `test_pipeline`) utilisent les nouveaux noms. Dans `test_reprise`, l'estimation d'essai a un `peakRatio` infini, pour éprouver l'aller-retour par `null`.

## 17. Positionnement robuste (#327, décembre 2026)

Une branche qui appelle le solveur de positions, ou qui comptait sur l'échec d'`absolute-pos` pour une tuile non reliée, doit reprendre ces changements.

| Avant | Après |
|---|---|
| `PositioningNs::RelativeTilePosition::rotationRadians` (toujours 0 dans `absolute-pos`) | `RelativeTilePosition::weight` : poids de la paire, fini et > 0, 1 par défaut. Un initialiseur `{a, b, translation, angle}` donne désormais un poids : le remplacer par `{a, b, translation}` ou `{a, b, translation, poids}` |
| `PositionSolution::rotations` | supprimé : le solveur ne résout plus de colonne de rotation. `TilePositionData::rotationRadians` reste, à 0 |
| `solveRelativePositions(tileCount, offsets, referenceIndex)`, SVD à poids égaux | même appel, 4e argument facultatif `RobustSolverSettings` (`huberIterations`, `huberThresholdPixels`, `rejectionThresholdPixels`) ; moindres carrés pondérés par Cholesky, IRLS de Huber, retrait des paires fausses (`PositionSolution::rejected`) |
| tuiles non reliées à la référence laissées en (0, 0), `connected = false` | `connected = false` toujours, mais chaque composante est résolue dans son propre repère (`PositionSolution::components`) ; `placeComponentsOnGrid(solution, nominalPositions, gridNeighbours)` la pose sur la grille nominale |
| `absolute-pos` échoue (« some tiles are disconnected from the reference ») | succès ; tuiles listées dans `result["isolatedTiles"]`, paires retirées dans `result["rejectedPairs"]`, paires manuelles contredites dans `result["manualPairsInConflict"]`. Le message traduit par `pipeline_worker.cpp` pour cet échec est retiré ; `pipeline_results.cpp` affiche ces trois clés « À vérifier » dans l'onglet Paire |
| toute mesure peut être dépondérée ou retirée | `RelativeTilePosition::isRejectable` (`true` par défaut) : à `false`, ni Huber ni le retrait ne la touchent. `absolute-pos` le met à `false` pour les paires manuelles |
| une paire au résidu trop fort est retirée dès que son retrait ne coupe pas sa composante | retirée seulement si son écart la désigne : jamais une paire d'une boucle seule (grille 2 × 2), d'une tuile de coin, ni l'une de deux mesures contradictoires seules à relier une tuile, sauf si elle est la seule paire automatique face à des paires manuelles. Leur écart reste réparti. La paire choisie est celle dont le retrait fait le plus baisser l'erreur totale, pas celle de plus fort résidu |
| checkpoint valide si nom, paramètres et empreinte des entrées concordent | en plus la version de format : `StepClass::checkpointFormatVersion()` (0 par défaut), clé `"formatVersion"` du manifest, absente = 0. `manual-matches` passe en version 1 : son ancien checkpoint est refait. Un step qui change le sens de ce qu'il sauvegarde incrémente sa version |
| `DataNs::PairMatches` sans origine | `PairMatches::source` (`MatchSource::Automatic` par défaut, `Manual` posé par `manual-matches`) ; clé `"source"` (`"automatic"` / `"manual"`) dans le checkpoint `PairMatches`, absente d'un ancien checkpoint = automatique. Un initialiseur agrégé `{a, b, direction, matches}` reste valide |
| paramètre `referenceTileId` seul | en plus `overlap`, `verticalOverlap` (recouvrements nominaux, transmis par l'interface comme aux steps d'appariement), `huberIterations`, `huberThreshold`, `rejectionThreshold`. Un ancien script reste valide ; un ancien checkpoint d'`absolute-pos` n'est plus reconnu (paramètres différents) et le step est refait |

## 18. Évolutions récentes (novembre – 12 décembre 2026)

| Avant | Après |
|---|---|
| `intensity-correction` ne dépendait que de `tiles` et `matches`, et lisait le niveau 3 via `PhaseCorrelationStepClass::readPixels` | exige `"positions"` en entrée (`intensity_correction_step.cpp`), lit le niveau 0 par bandes via `TilePixelReaderClass::readRegion`, calcule la saturation avant réduction, échantillonne par réservoir (`maxSamplesPerPair`), résout par composante connexe et sérialise `disconnectedComponents` (#358) |
| `fusion` utilisait `outputDirectory` | paramètre `cacheDirectory` (dossier de travail `<Documents>/Polyptik/.cache/`), lecteur `CachedTiffReaderClass`, préservation ICC et résolution TIFF (#204, #331) |
| `sift` et `lightglue` sans `minConfidence` ni affinage | `sift` pyramidal (`chooseDetectionLevel`) + affinage pleine résolution ; `lightglue` expose `minConfidence` et affine en pleine résolution (#355) |
| pas de saisie manuelle ni d'export 8 bits / JPEG | step `manual-matches`, export `export` non destructif avec `filename` et `.jpg`/`.jpeg`, et `exportTiffRegionToEightBitTiff` (#364) |
| SVG du logo dans `Logo/` | SVG déplacés dans `resources/logo/` |

## 19. Nettoyage du code mort (14/12/2026)

Un audit a relevé du code qu'aucun step, aucune fenêtre ni aucun test n'appelait (vérifié par `git grep` sur `src/`, `include/`, `tests/` et `cmake/` ; les sources sont prises par `GLOB_RECURSE`, aucun CMake ne les nomme). Une branche qui s'en servait doit passer par le remplaçant indiqué.

| Supprimé | À utiliser à la place |
|---|---|
| `include/frontend/PipelineJson.h`, `src/frontend/PipelineJson.cpp` (`FrontendNs::makeStep`, `parameterFromText`, `pipelineToJson`, `pipelineToString`, `writePipelineJson`) | `FrontendNs::ProjectSetupModelClass::createBackendScript` (`project_setup_model.h`) |
| `algorithms/stitching/positioning/tile_positioner.{h,cpp}` (`PositioningNs::computeTilePositions`, `PositioningSettings`) | le step `absolute-pos`, qui part des matches du pipeline, et `PositioningNs::solveRelativePositions` (`position_solver.h`) |
| `GraphCutNs::ImagePretreatmentClass::parseTileName` | `TileClass::getGridRow()` / `getGridColumn()` ; il n'était plus appelé que par `computeTilePositions` |
| `algorithms/seamline/dynamic_programming_dijkstra/overlay.{h,cpp}` (`drawSeamNetwork`) | — (illustration jamais branchée) |
| `StepsNs::readTileRegion` (`matching_step_utils.h`) | `StepsNs::readMatchingRegion` ou `IONs::TilePixelReaderClass` |
| `IONs::copyFileReplacing` (`file_replacement.h`) | `IONs::copyFileWithoutReplacing`, ou un temporaire suivi de `IONs::replaceFile` |
| `Vote2DNs::VoteRejectorClass::toEqualizationJson` | `filterPairMatches`, puis la translation de `PairMatches::featureMatches` |
| `DataNs::TileImage`, `DataNs::TileImages` (`algorithm_types.h`) | `DataNs::TileClass` (fiche sans pixels) et `IONs::readTileLevel` |
| `DataNs::BlockId`, `TileClass::getBlockAt` (`tile.h`) | — |
| outils Zoom, Sélection, Point et Mesure de la barre latérale (`left_toolbar.cpp`) | Barre latérale et outils associés (`left_toolbar.cpp`, `left_toolbar.h`) | Barre supprimée. L'outil Recadrer est désormais intégré aux commandes du mode Image finale. Le déplacement de la vue reste disponible directement dans le canvas. || — : aucun code ne réagissait à leur choix. Restent Main et Recadrer ; `LeftToolbar::kCropToolIndex` vaut 1, et la barre ne s'affiche plus qu'en mode Image finale |
| lien explicite `opencv_dnn` (`cmake/backend.cmake`) | `${OpenCV_LIBS}`, qui contient déjà `opencv_dnn` : `dnn` est un composant exigé par `find_package(OpenCV …)` |

## 20. Le logiciel s'appelle Polyptik (14/12/2026)

Seul le nom affiché du logiciel change : il reste destiné au KIK-IRPA, dont les mentions (institution, cahier des charges, notebooks, dépôt GitHub) ne bougent pas. Les identifiants du code et du build gardent leur nom (`kikirpa_backend`, `kikirpa_frontend`, `KIKIRPA_WORK_DIRECTORY`, `KIKIRPA_VCPKG_ROOT`, exécutable `stitching`).

| Avant | Après |
|---|---|
| fichier de projet `.kikproj` | `.projPolyptik` ; un ancien `.kikproj` ne s'ouvre plus que par « Tous les fichiers (*) » ou en le renommant |
| titre « KIK-IRPA Assemblage », filtre « Projet KIK-IRPA », rapport « Rapport d’assemblage KIK-IRPA » | « Polyptik », « Projet Polyptik », « Rapport d’assemblage Polyptik » |
| dossier de travail `<Documents>/KIK-IRPA Assemblage` (`IONs::WORK_DIRECTORY_NAME`) | `<Documents>/Polyptik` ; l'ancien dossier n'est ni lu ni déplacé |
| réglages Qt (organisation `KIK-IRPA`, application `Assemblage` / `KIK-IRPA Assemblage`) | `Polyptik` / `Polyptik` : la liste des projets récents repart vide |
