# LightGlueStepClass

Le step est enregistré sous `lightglue` dans `core/pipeline/pipeline_builder.cpp`.
Son interface est `steps/lightglue_step.h`, son implémentation `steps/lightglue_step.cpp`,
dans le namespace `StepsNs`.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Sortie | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `vote-2d`, `manual-matches`, `absolute-pos`, `intensity-correction` |

- **Lit** dans chaque fiche de `tiles` : l'identifiant, les voisines de droite et du dessous, et le chemin de l'image source, relue en entier (8/16 bits non signés, 1, 3 ou 4 canaux).
- **Lit aussi**, si le pipeline en contient (step `overlap-estimation` placé avant), `overlapEstimates` : la zone commune de chaque paire vient alors de la translation mesurée, au lieu de la première passe interne. Ce n'est pas une entrée déclarée : sans elle, le step fonctionne comme avant ([OverlapEstimationStep.md](OverlapEstimationStep.md#qui-lit-cette-sortie)).
- **Lit aussi**, hors du DataStore, le modèle ONNX `modelPath`.
- **Écrit** dans `matches` une entrée par paire réussie (une tuile A et sa voisine de droite ou du dessous, B) : `tileIdA`, `tileIdB`, `direction`, au moins `minMatches` points appariés par LightGlue `pointsInA` ↔ `pointsInB`, avec un score entre 0 et 1 par point dans `confidenceScores`, et la translation de B dans A (`translationX`, `translationY`). Les coordonnées sont en pixels de pleine résolution, dans le repère de chaque tuile entière. Une paire en échec n'y figure pas : elle est dans `failures`.

`getResult()` : `pairs`, `failures` (`{idA, idB, reason}`), et `error` en cas d'échec.

## Configuration JSON

```json
{
  "pipeline": {
    "steps": [
      {"name": "import", "parameters": [{"valueType": "string", "name": "path", "value": "images/"}]},
      {"name": "lightglue", "parameters": [
        {"valueType": "string", "name": "modelPath", "value": "/chemin/modele.onnx"},
        {"valueType": "int", "name": "minMatches", "value": 4},
        {"valueType": "float", "name": "overlap", "value": 0.2},
        {"valueType": "float", "name": "verticalOverlap", "value": 0.0},
        {"valueType": "float", "name": "railMargin", "value": 0.0},
        {"valueType": "float", "name": "minConfidence", "value": 0.6}
      ]}
    ]
  }
}
```

Les valeurs absentes gardent les défauts : `modelPath` vide, `minMatches = 4`, `overlap = 0.2`,
`verticalOverlap = 0` (paires verticales au même recouvrement que `overlap`), `railMargin = 0` (marge du rail de la
première passe, en px ; `0` = 5 % de la tuile), `minConfidence = 0.6`.
`StepClass::importConfig()` vérifie les noms, types et doublons. Le step vérifie les contraintes
métier : chemin non vide, minimum positif dans la plage `int`, recouvrement fini dans `(0, 1)`, `verticalOverlap`
nul ou dans `(0, 1)`, `railMargin` fini et non négatif, `minConfidence` fini dans `[0, 1]`.
L'ancien format `options` / `type` / `key` n'est plus accepté ; utiliser `parameters` / `valueType` /
`name`. Les anciennes clés de script `model_path` et `min_matches` sont refusées. Les paramètres
internes `model_path`, `min_confidence` et `max_matches` (défaut `150`, relevé à `minMatches` si `minMatches > 150`, `0` = illimité) du matcher sont gérés par `LightGlueMatcherClass` (`model_path`, `min_confidence` et `max_matches` sont traduits par le step).

## Entrées, bandes et coordonnées

Entrée : `DataNs::TileList` sous `tiles`. Les voisins droits et inférieurs sont traités une seule fois.
Les images sources sont lues en 8/16 bits non signés (1, 3 ou 4 canaux), sans modifier leurs pixels.

Chaque paire passe par `OverlapEstimatorClass::estimate()` puis `computeCommonAreas()` (ou réutilise `overlapEstimates` si présent) ; la tuile A est gardée en cache entre ses paires droite/dessous.
Le matcher reçoit seulement les rectangles communs, pas les tuiles entières.
Les points sont affinés en pleine résolution par `StitchingNs::refineMatchesAtFullResolution` dans le matcher, puis validés dans les bandes par le step avant que les origines respectives des rectangles ne soient ajoutées
à `pointsInA` et `pointsInB`. Leur différence est ajoutée à `translationX` et `translationY`.
Les coordonnées finales sont en pleine résolution dans le repère de chaque tuile ;
`pointsInA - pointsInB` estime la translation de B dans A.

La limite de 3200 pixels du matcher s'applique aux bandes transmises. Une bande dont le grand côté
reste supérieur à cette limite est encore réduite, avec deux facteurs d'échelle pour restaurer les points avant l'affinage pleine résolution.
Le step valide `minConfidence` dans `[0, 1]`, le transmet au matcher (`"min_confidence"`), et accepte les scores finis dans `[0, 1]`.
Après le filtrage par confiance minimale et avant l'affinage pleine résolution, le matcher conserve au plus `max_matches` meilleures correspondances (150 par défaut, `0` = illimité), triées par score décroissant en écartant d'abord les points invalides (`NaN`).
Aucun RANSAC, positionnement global ni assemblage n'est effectué.

## Sortie et erreurs

Le DataStore reçoit `vector<DataNs::PairMatches>` sous `matches`.
`getOutput()` retourne `LightGlueOutput`, avec `key`, `value` et `type`. Sa sérialisation explicite
contient les points, scores, identifiants et translations (`tileIdA`, `tileIdB`, `direction`, `matches`,
`pointsInA`, `pointsInB`, `confidenceScores`, `translationX`, `translationY`).

`getResult()` remplace l'ancien `exportData()` et contient seulement le résumé destiné au journal :

```json
{"pairs": 3, "failures": [{"idA": 0, "idB": 2, "reason": "overlap estimation failed"}]}
```

Une paire en échec est ignorée et les autres sont traitées. Si aucune paire ne réussit, le step
renvoie `false` et ajoute `error`. Une erreur globale (configuration, graphe, chargement du modèle)
arrête le step. La sortie précédente est remplacée par une liste vide au début de chaque exécution.
Le modèle est réutilisé tant que `modelPath`, `minConfidence` et le plafond effectif `max_matches` restent inchangés. Un objet step n'est pas partagé entre
plusieurs exécutions simultanées.

## Code commun avec SIFT

`steps/matching_step_utils.h` et `.cpp` regroupent `collectPairs`, `readImage`, `validateMatches`, `restoreCoordinates`,
`serializeOutput`, `findOverlapEstimates`, `findEstimatedTranslation`, `overlapForDirection`, `checkOverlaps`,
`measuredOverlapFraction` et `calibrateOverlap`. SIFT et LightGlue délèguent ces opérations au même module.

## Compilation et tests

ONNX Runtime et le modèle de test sont téléchargés par CMake à la configuration (voir [BUILD.md](../BUILD.md)).
La fabrique de matcher permet de tester le step sans remplacer l'estimation réelle du recouvrement.

Les tests GoogleTest du step vérifient le découpage horizontal/vertical en 8/16 bits, le recalage,
les scores sous 0.6, le plafonnement Top-150 (et `max_matches`), la sérialisation, les succès partiels, les erreurs d'images, les relances,
les paramètres, le registre JSON et l'échec de chargement du vrai matcher.

Le test `lightglue_model` (label `integration`) tourne avec un vrai modèle, en local comme en CI :

```sh
ctest --test-dir <build> -R '^lightglue_model$' --output-on-failure
```

Il utilise une translation connue et vérifie les correspondances 8/16 bits.

## Modèle vérifié

| | |
|---|---|
| Modèle | `raco_aliked_lightglue_pipeline_k1024.onnx` |
| Provenance | [fabio-sim/LightGlue-ONNX](https://github.com/fabio-sim/LightGlue-ONNX/releases/tag/v3.0), version v3.0 |
| ONNX Runtime | 1.20.1, CPU, Windows x64 |

Le modèle n'est pas versionné dans le dépôt. CMake le télécharge pour les tests ; pour exécuter le step, donner son chemin dans `modelPath`.
Les modèles batchés LightGlue-ONNX v2.0 (ex. `superpoint_lightglue_pipeline.onnx`, `disk_lightglue_pipeline.onnx`, dont le tenseur `keypoints` est en `INT64`) sont également supportés, en plus des modèles batchés v3.0 (`keypoints` en `FLOAT`) et des modèles à deux entrées (v0.x).

Sur 4 tuiles réelles de 5176×5176 pixels (16 bits), comparaison avec la corrélation de phase :

| Paire | Corrélation de phase | LightGlue | Points | Temps (CPU) |
|---|---|---|---|---|
| 1 → droite 4 | (4063,63 ; 30,25) | (4064,11 ; 31,27) | 828 | 31 s |
| 2 → bas 1 | (23,59 ; 4086,64) | (23,79 ; 4086,11) | 818 | 20 s |
| 2 → droite 3 | (4070,87 ; -18,54) | (4071,12 ; -18,76) | 837 | 17 s |
| 3 → bas 4 | (23,75 ; 4133,40) | (23,81 ; 4133,83) | 882 | 15 s |

L'écart maximal est de 1,02 pixel. La corrélation de phase sert ici de référence indépendante, mais ce n'est
pas une vérité terrain.
