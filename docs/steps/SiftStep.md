# SiftStepClass

Appariement SIFT des voisines droite et inférieure, enregistré sous `sift` dans le registre
`core/pipeline/pipeline_builder.cpp`. Classe : `StepsNs::SiftStepClass`, fichiers
`steps/sift_step.h` et `steps/sift_step.cpp`.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Sortie | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `vote-2d`, `manual-matches`, `absolute-pos`, `intensity-correction` |

- **Lit** dans chaque fiche de `tiles` : l'identifiant, les voisines de droite et du dessous, et les pixels des tuiles (8/16 bits non signés, 1, 3 ou 4 canaux) au niveau pyramidal sélectionné (niveaux 0, 1 ou 2 via `IONs::readTileLevel`) puis par régions pleine résolution (`IONs::TilePixelReaderClass::readRegion`) pour l'affinage.
- **Lit aussi**, si le pipeline en contient (step `overlap-estimation` placé avant), `overlapEstimates` : la zone commune de chaque paire vient alors de la translation mesurée, au lieu de la première passe interne. Ce n'est pas une entrée déclarée : sans elle, le step fonctionne comme avant ([OverlapEstimationStep.md](OverlapEstimationStep.md#qui-lit-cette-sortie)).
- **Écrit** dans `matches` une entrée par paire réussie (une tuile A et sa voisine de droite ou du dessous, B) : `tileIdA`, `tileIdB`, `direction`, au moins `minMatches` points SIFT appariés `pointsInA` ↔ `pointsInB`, avec un score entre 0 et 1 par point dans `confidenceScores`, et la translation de B dans A (`translationX`, `translationY`). Les coordonnées sont en pixels de pleine résolution, dans le repère de chaque tuile entière. Une paire en échec n'y figure pas : elle est dans `failures`.

`getResult()` : `pairs`, `failures` (`{idA, idB, reason}`), et `error` en cas d'échec.

## Script JSON

```json
{
  "pipeline": {
    "steps": [
      {"name": "import", "parameters": [{"valueType": "string", "name": "path", "value": "images/"}]},
      {"name": "sift", "parameters": [
        {"valueType": "float", "name": "overlap", "value": 0.2},
        {"valueType": "float", "name": "verticalOverlap", "value": 0.0},
        {"valueType": "float", "name": "railMargin", "value": 0.0},
        {"valueType": "int", "name": "maxFeatures", "value": 500},
        {"valueType": "float", "name": "loweRatio", "value": 0.75},
        {"valueType": "float", "name": "contrastThreshold", "value": 0.01},
        {"valueType": "float", "name": "claheClipLimit", "value": 2.0},
        {"valueType": "int", "name": "minMatches", "value": 4}
      ]}
    ]
  }
}
```

Les valeurs montrées sont les défauts. Les paramètres absents gardent leur valeur par défaut.
`StepClass::importConfig()` vérifie les noms, types et doublons. Le step contrôle les contraintes
métier : `overlap` et `loweRatio` finis dans `(0, 1)`, `verticalOverlap` nul (comme `overlap`) ou dans `(0, 1)`,
`railMargin` (marge du rail de la première passe, en px ; `0` = 5 % de la tuile) fini et non négatif, `maxFeatures` et `minMatches` entiers dans
`[4, INT_MAX]`, `minMatches <= maxFeatures`, `contrastThreshold` fini et positif,
`claheClipLimit` fini et non négatif. Zéro désactive CLAHE.

Le main réorganisé utilise `parameters` / `valueType` / `name`, et non l'ancien format
`options` / `type` / `key`. Les paramètres snake_case internes de `SiftMatcher` ne changent pas :
le step assure la traduction. Les scripts ne doivent plus utiliser `max_features`, `lowe_ratio`, etc.
Il n'existe plus de cible `stitching_run` sur ce main ; utiliser `PipelineNs::buildPipeline()` ou
`buildPipelineFromFile()` depuis l'application.

## Traitement et coordonnées

Entrée : `DataNs::TileList` sous `tiles`. Le step valide le graphe, estime les zones communes via `OverlapEstimatorClass::estimate()` / `computeCommonAreas()` (ou utilise directement `overlapEstimates` si présent), et met en cache la tuile A entre ses paires de droite et du dessous.

Avec `overlapEstimates` (ou une zone commune estimée), `chooseDetectionLevel` choisit le niveau pyramidal le plus réduit (0, 1 ou 2) où les deux dimensions de la bande commune restent $\ge 128$ px, lit via `IONs::readTileLevel`, puis exécute SIFT (`SiftMatcherClass` : normalisation robuste `[0,5 %, 99,5 %]` hors fond noir, grille spatiale $4 \times 4$, ratio de Lowe et cross-check bidirectionnel). Si la détection a eu lieu à un niveau réduit ($> 0$), les points sont ramenés en pleine résolution, une médiane préliminaire est recalculée, et les correspondances sont affinées au sous-pixel sur des régions pleine résolution (`TilePixelReaderClass::readRegion` + `StitchingNs::refineMatchesInRegions`).
La translation de B dans A est `pointsInA - pointsInB`, en pleine résolution.

Sortie : `vector<DataNs::PairMatches>` sous `matches`. `getOutput()` retourne `SiftOutput`,
avec `key`, `value`, `type`. Sa conversion JSON explicite conserve les correspondances détaillées
(`tileIdA`, `tileIdB`, `direction`, `matches`, `pointsInA`, `pointsInB`, `confidenceScores`,
`translationX`, `translationY`). Aucun RANSAC ni assemblage n'est réalisé.

## Échecs et journal

Une paire non mesurable est ignorée et listée dans `getResult()["failures"]` avec
`idA`, `idB`, `reason`. Les autres paires continuent, y compris après un fichier illisible.
Le step renvoie `false` si aucune paire ne réussit, ou en cas d'erreur globale de configuration
ou de graphe. La sortie précédente est remplacée par une liste vide au début du traitement.

`getResult()` (anciennement `exportData()`) est un résumé :

```json
{"pairs": 3, "failures": [{"idA": 0, "idB": 2, "reason": "overlap estimation failed"}]}
```

Un échec ajoute `error`. Les points restent dans le DataStore, le checkpoint et `getOutput()` ;
ils ne sont pas recopiés dans le journal.

## Fonctions communes

`steps/matching_step_utils.h` et `.cpp` regroupent `collectPairs`, `readImage`, `validateMatches`,
`restoreCoordinates`, `serializeOutput`, `findOverlapEstimates`, `findEstimatedTranslation`,
`overlapForDirection`, `checkOverlaps`, `measuredOverlapFraction` et `calibrateOverlap`.
SIFT et LightGlue délèguent ces opérations aux mêmes helpers.

## Tests

`tests/steps/CMakeLists.txt` enregistre les tests GoogleTest (compilés automatiquement par `cmake/backend.cmake`).

```sh
cmake -S . -B build/sift -DBUILD_TESTING=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON
cmake --build build/sift --target test_sift_step pipeline_tests
ctest --test-dir build/sift -R 'SiftStepTest|Pipeline' --output-on-failure
```

Les tests emploient de vraies textures synthétiques et de vrais TIFF 8/16 bits : directions,
grille, sérialisation, paramètres, succès partiel, échec total et relance, import puis SIFT,
construction depuis JSON et aller-retour de configuration. Ils nécessitent OpenCV, libtiff,
nlohmann_json, GoogleTest et les dépendances du CMake racine (dont Qt6).
