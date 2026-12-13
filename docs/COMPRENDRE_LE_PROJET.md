# Comprendre le projet KIKIRPA-CPP

Ce guide est **la page à lire en premier**. Il explique comment les pièces du projet s'assemblent : ce que fait le logiciel, comment on le fait tourner, ce que chaque étape reçoit et produit, ce qui marche et ce qui manque. Il renvoie aux pages détaillées pour le reste.

| Pour… | Lire |
|---|---|
| comprendre le projet dans son ensemble | **ce guide** |
| installer le projet sur son poste et lancer l'application | [DEMARRER.md](DEMARRER.md) |
| compiler : dépendances et options | [BUILD.md](BUILD.md) |
| trouver un fichier dans le code | [CARTE_ARCHITECTURE.md](CARTE_ARCHITECTURE.md) |
| écrire du code et ouvrir une PR | [CONVENTIONS.md](CONVENTIONS.md) |
| le format du script et les checkpoints en détail | [core/Pipeline.md](core/Pipeline.md) |
| un step précis : ses entrées, ses sorties, ses paramètres | [steps/](steps/) |
| ajouter un step | [steps/AJOUTER_UN_STEP.md](steps/AJOUTER_UN_STEP.md) |
| un algorithme précis | [algorithms/](algorithms/) |
| retrouver un ancien nom de fichier ou de classe | [MIGRATION_REORGANISATION.md](MIGRATION_REORGANISATION.md) |

> L'état décrit ici est celui de `main` au **12/12/2026**. Pour savoir qui travaille sur quoi, voir les issues et les pull requests sur GitHub.

---

## 1. Le projet en une page

Une œuvre est photographiée en **tuiles** : des images qui se recouvrent, rangées en grille (ligne, colonne). Le logiciel doit en faire **une seule image**, sans décalage, sans différence de luminosité et sans couture visible.

Le travail est découpé en **étapes**, exécutées dans l'ordre :

| # | Étape | Question à laquelle elle répond | Step sur main |
|---|---|---|---|
| 1 | Import | Quelles tuiles, où dans la grille ? | ✅ `import` |
| 2 | Recouvrement | De combien les tuiles se chevauchent-elles vraiment ? | ✅ `overlap-estimation` (utilisé par `phase-correlation`, `sift` et `lightglue` quand il précède) |
| 3 | Appariement | De combien B est-elle décalée par rapport à A, pour chaque paire de voisines ? | ✅ `phase-correlation`, `sift`, `lightglue` (un seul au choix) |
| 4 | Rejet des aberrants | Quels points appariés sont faux ? | ✅ `vote-2d` (facultatif) et `manual-matches` (saisie manuelle) |
| 5 | Positionnement global | Où placer chaque tuile pour respecter au mieux tous les décalages ? | ✅ `absolute-pos` |
| 6 | Intensité | Quelle tuile est plus claire ou plus sombre que ses voisines ? | ✅ `intensity-correction` (calcule les gains et le champ) |
| 7 | Seamline | Où passe la couture entre deux tuiles ? | ✅ `graphcut` ou `dynamic-programming-dijkstra` (un seul au choix : les deux produisent `territories`) |
| 8 | Assemblage | Fabriquer l'image finale | ✅ `fusion` (bloc par bloc, avec égalisation d'intensité et profil ICC) |
| 9 | Vérification | L'image finale a-t-elle des trous, des coutures visibles, des tuiles mal placées ? Ses métadonnées correspondent-elles à la référence ? | ✅ `final-verification` (« Contrôle qualité » dans l'onglet Chaîne) |
| 10 | Export | Écrire le fichier final | ✅ `export` (TIFF 16/8 bits, JPEG, PSD ou PSB) |

**Sur `main`, le pipeline va des tuiles jusqu'à l'image finale** : `fusion` écrit la mosaïque sur disque bloc par bloc, `export` la publie (§5).

---

## 2. Comment le code est organisé, et pourquoi

### Trois couches

```
 frontend/ (Qt)            interface : écrit le script, lance le calcul dans un thread (§9)
      │ écrit un script JSON, lance le pipeline
      ▼
 core/                     le moteur : lit le script, enchaîne les steps, sauve les checkpoints
      │ appelle execute() sur chaque step
      ▼
 steps/                    les adaptateurs : un step lit ses entrées dans le DataStore,
      │                    appelle un algorithme, range ses sorties dans le DataStore
      ▼
 algorithms/               le calcul pur : ne connaît ni le pipeline, ni le JSON du script
```

- **Un algorithme** (`algorithms/…`) reçoit des images ou des structures C++ et renvoie un résultat. Il peut être testé seul.
- **Un step** (`steps/…`, une classe qui hérite de `StepNs::StepClass`) fait le lien entre le pipeline et un algorithme. Il déclare son nom, ses paramètres, ses entrées et ses sorties.
- **Le moteur** (`core/…`) ne connaît aucun algorithme. Il exécute des steps.

### Les quatre notions du moteur

| Notion | Ce que c'est | Code |
|---|---|---|
| **Script** | le fichier JSON qui dit quels steps exécuter, dans quel ordre, avec quels paramètres | `core/config/pipeline_config.h` |
| **Registre** | la table « nom JSON → classe C++ » : `"sift"` → `SiftStepClass` | `stepRegistry()` dans `pipeline_builder.cpp` |
| **DataStore** | un casier partagé par les steps, indexé par clé (`"tiles"`, `"matches"`…). Un step y lit ses entrées et y range ses sorties | `core/step/data_store.h` |
| **Checkpoint** | la copie sur disque des sorties de chaque step, pour reprendre un run sans tout refaire | `core/checkpoint/` |

### Pourquoi cette architecture

- **Interchangeabilité** : `phase-correlation`, `sift` et `lightglue` produisent la même sortie (`matches`, de type `PairMatches`). On change de méthode en changeant une ligne du script, sans toucher au code des étapes suivantes.
- **Vérification avant de lancer** : chaque step déclare ses entrées et ses sorties. `buildPipeline` refuse un script où une entrée n'est produite par aucun step précédent (par exemple `graphcut` sans `absolute-pos`), avant d'avoir lu une seule image.
- **Reprise** : sur de grandes œuvres, un run peut durer longtemps. Les checkpoints permettent de reprendre après un arrêt, ou de refaire seulement les steps dont on a changé les paramètres.
- **Une interface qui pilote sans savoir calculer** : le front n'a qu'à écrire un script JSON et lancer le pipeline. Il n'appelle aucun algorithme directement.
- **Ne jamais charger toute l'œuvre en mémoire** : voir §6.

---

## 3. Faire tourner le pipeline aujourd'hui

### En ligne de commande

Compiler la cible `stitching`, écrire le script ci-dessous (par exemple dans `D:/oeuvre/pipeline.json`), puis :

```sh
build/<preset>/stitching --pipeline D:/oeuvre/pipeline.json
```

Après un échec, corriger la cause (un paramètre, un fichier) puis relancer avec `--resume` : les steps déjà faits ne sont pas refaits. Sans argument, `stitching` ouvre l'interface graphique, d'où l'on peut aussi lancer le calcul. Options et codes de sortie : [core/Pipeline.md](core/Pipeline.md#lancer-un-pipeline).

### Un script de l'import à l'export

Les chemins relatifs se lisent depuis le dossier du script : ici, les images sont dans `D:/oeuvre/tuiles/`.

```json
{
  "pipeline": {
    "steps": [
      { "name": "import",
        "parameters": [
          { "valueType": "string", "name": "path", "value": "tuiles" },
          { "valueType": "string", "name": "format", "value": "img_C(\\d+)_R(\\d+)\\.tif" }
        ] },
      { "name": "phase-correlation",
        "parameters": [ { "valueType": "int", "name": "level", "value": 2 } ] },
      { "name": "absolute-pos" },
      { "name": "intensity-correction" },
      { "name": "graphcut",
        "parameters": [ { "valueType": "float", "name": "scale", "value": 0.25 } ] },
      { "name": "fusion" },
      { "name": "export",
        "parameters": [ { "valueType": "string", "name": "outputDirectory", "value": "resultat" } ] }
    ]
  },
  "run": { "checkpointDirectory": "checkpoints" }
}
```

- Un paramètre absent garde sa valeur par défaut. Les paramètres de chaque step sont dans sa fiche ([steps/](steps/)).
- **Les tuiles et leur case.** Ici, `import` lit la case de chaque tuile dans le nom des fichiers (`format`). Pour des noms libres, comme les vraies données (`1_no filter f8 v30 20cm.tif`), on donne plutôt la **liste `tiles`** : pour chaque tuile, son fichier, sa ligne et sa colonne. C'est ce qu'écrit l'interface. Sans liste, si aucun nom ne donne sa case, il suffit de donner le nombre de colonnes (`columns`) : les images remplissent la grille dans l'ordre de leurs noms. Le nom des fichiers n'est donc jamais exigé. `import` en déduit l'`id` de chaque tuile ; ensuite, tous les steps n'utilisent que lui. Explication : [steps/ImportStep.md](steps/ImportStep.md).
- **Piège n° 2 : un seul step d'appariement.** `phase-correlation`, `sift` et `lightglue` écrivent tous dans `matches`. Si un script en contient deux, `buildPipeline` l'accepte, mais le second écrase le résultat du premier.
- `lightglue` demande un modèle ONNX (`modelPath`) : [steps/LightGlueStep.md](steps/LightGlueStep.md).

### Ce que l'on voit dans la console

Une ligne par step, avec son compte rendu (`getResult()`) :

```
Step 1/7 OK {"tiles":6}
Step 2/7 OK {"confidence":[...],"failures":[],"level":2,"pairs":7}
Step 3/7 OK {"failures":[],"pairs":7,"positions":6}
...
```

En cas d'échec : `Step 3/7 failed: <raison>`, et le run s'arrête. La sortie d'erreur rappelle le step fautif et la commande `--resume` à lancer.

### Ce que l'on trouve sur le disque

```
<Documents>/KIK-IRPA Assemblage/.cache/script_<id>/pyramids/   un TIFF pyramidal par image, écrit par import
<Documents>/KIK-IRPA Assemblage/.cache/script_<id>/mosaic/     la mosaïque assemblée par fusion (image, provenance, masque)
D:/oeuvre/resultat/mosaic.tif          l'image publiée par export
D:/oeuvre/checkpoints/
├── run.json                           le script complet + l'état du run, réécrit après chaque step
├── 00_import/
│   ├── tiles.json                     la sortie du step
│   └── manifest.json                  écrit en dernier : sa présence marque le checkpoint complet
├── 01_phase-correlation/  matches.json, manifest.json
├── 02_absolute-pos/       positions.json, pairResiduals.json, manifest.json
├── 03_intensity-correction/  intensityCorrection.json, manifest.json
├── 04_graphcut/           territories.json, manifest.json
├── 05_fusion/             mosaic.json, manifest.json
└── 06_export/             manifest.json
```

Relancer le même script avec `--resume` reprend où le run s'était arrêté, et saute les steps dont le checkpoint est encore valide. Détails : [core/Pipeline.md](core/Pipeline.md#reprise-pause-checkpoints).

---

## 4. Ce que chaque step reçoit et produit

### Vue d'ensemble

```
                 ┌─────────┐
  images .tif ──►│ import  │──► tiles ─────────────┬──────────────────┬───────────────────┐
                 └─────────┘                       │                  │                   │
                                                   ▼                  │                   │
                    ┌───────────────────────────────────────┐         │                   │
                    │ phase-correlation  OU  sift  OU  lightglue │    │                   │
                    └───────────────────────────────────────┘         │                   │
                                                   │ matches          │
                                                   ▼                  │
                                             ┌───────────┐            │
                                             │  vote-2d  │            │
                                             └───────────┘            │
                                                   │ matches          │
                                                   ▼                  │
                                          ┌──────────────┐            │
                                          │ absolute-pos │            │
                                          └──────────────┘            │
                                                   │ positions        │
                                      ┌────────────┴────────────┐     │
                                      ▼                         ▼     │
                         ┌──────────────────────┐         ┌──────────┐│
                         │ intensity-correction │         │ graphcut │◄┘
                         └──────────────────────┘         └──────────┘
                                      │ intensityCorrection     │ territories
                                      ▼                         ▼
                                 ┌────────────────────────────────────┐
                                 │               fusion               │──► mosaic ──► export
                                 └────────────────────────────────────┘
```

Non dessinés : `dynamic-programming-dijkstra`, l'autre méthode de couture, se met à la place de `graphcut`. Il lit `tiles`, `positions` et `intensityCorrection`, et produit `territories` (lus par `fusion`) et `seamlines` (le tracé de chaque couture) depuis #137. `overlap-estimation` lit `tiles` et produit `overlapEstimates` : le recouvrement réel de chaque paire, mesuré au pixel près. C'est la première passe de `phase-correlation`, `sift` et `lightglue` : placé avant eux, il leur donne leur point de départ ; sans lui, chacun la fait lui-même.
| Step | Paramètres principaux | Entrées | Sortie | Fiche |
|---|---|---|---|---|
| `import` | `path`, `tiles` (liste des tuiles), `format`, `columns`, `cacheDirectory`, `cacheMaxAgeDays`, `effectiveBitDepth`, `maximumWorkers`, `memoryBudgetMiB` | — | `tiles` : `Tiles` | [ImportStep.md](steps/ImportStep.md) |
| `overlap-estimation` | `overlap`, `verticalOverlap`, `overlapCalibration`, réglages de la corrélation (marge automatique de 10 %) | `tiles` | `overlapEstimates` : `OverlapEstimates` | [OverlapEstimationStep.md](steps/OverlapEstimationStep.md) |
| `phase-correlation` | `overlap`, `verticalOverlap`, `overlapCalibration`, `level` (0–3), réglages de la corrélation | `tiles` (+ `overlapEstimates` si présente) | `matches` : `PairMatches` | [PhaseCorrelationStep.md](steps/PhaseCorrelationStep.md) |
| `sift` | `overlap`, `verticalOverlap`, `railMargin`, `maxFeatures`, `loweRatio`, `minMatches`… | `tiles` (+ `overlapEstimates` si présente) | `matches` : `PairMatches` | [SiftStep.md](steps/SiftStep.md) |
| `lightglue` | `modelPath`, `minMatches`, `overlap`, `verticalOverlap`, `railMargin`, `minConfidence` | `tiles` (+ `overlapEstimates` si présente) | `matches` : `PairMatches` | [LightGlueStep.md](steps/LightGlueStep.md) |
| `vote-2d` | `seuil`, `case`, `minMatches`, `minInliers`, `maxSecondPeakRatio`, `overlapMargin` | `matches` | `matches` : `PairMatches` | [Vote2DStep.md](steps/Vote2DStep.md) |
| `manual-matches` | `corrections` (points saisis à la main, vide par défaut ; une paire écartée est ajoutée) ; après `vote-2d` | `tiles`, `matches` | `matches` : `PairMatches` | [ManualMatchesStep.md](steps/ManualMatchesStep.md) |
| `absolute-pos` | `referenceTileId`, `overlap`, `verticalOverlap`, `huberIterations`, `huberThreshold`, `rejectionThreshold` | `tiles`, `matches` | `positions` : `Positions`, `pairResiduals` : `PairResiduals` | [AbsolutePosStep.md](steps/AbsolutePosStep.md) |
| `intensity-correction` | `method`, seuils, itérations | `tiles`, `matches`, `positions` | `intensityCorrection` : `IntensityCorrection` | [IntensityCorrectionStep.md](steps/IntensityCorrectionStep.md) |
| `graphcut` | `scale` (0,25 par défaut) | `tiles`, `positions` | `territories` : `Territories` | [GraphCutStep.md](steps/GraphCutStep.md) |
| `final-verification` | `inputImagePath`, `outputImagePath` | `mosaic`, `exportedImage`, `tiles`, `positions`, `pairResiduals` s'ils sont présents | `verificationReport` : `VerificationReport` | [FinalVerificationStep.md](steps/FinalVerificationStep.md) |
| `dynamic-programming-dijkstra` | `method`, `costFunction`, `corridorRadius` | `tiles`, `positions`, `intensityCorrection` | `territories` : `Territories`, `seamlines` : `Seamlines` | [dp-dijkstrat.md](steps/dp-dijkstrat.md) |
| `fusion` | `cacheDirectory` | `tiles`, `positions`, `territories` (+ `intensityCorrection` si présente) | `mosaic` : `Mosaic` | [FusionStep.md](steps/FusionStep.md) |
| `export` | `outputDirectory`, `format`, `filename`, `splitLayers`, `removeMosaicCache` | `mosaic` (+ `tiles` pour les calques PSD/PSB) | `exportedImage` : `ExportedImage` ; publie `.tif`, `.jpg`, `.psd` ou `.psb` (numéroté sans écraser ; PSB par défaut au-delà de 4 Gio) | [ExportStep.md](steps/ExportStep.md) |

Chaque step a aussi un compte rendu, `getResult()` : compteurs, `failures` (paires ignorées, avec la raison) et `error` en cas d'échec. Il est affiché dans la console, mais il n'est pas une sortie du pipeline.
`final-verification` publie son rapport complet dans `getResult()` et dans le DataStore; il compare les métadonnées, pas les pixels.

### Les types de données, et leur JSON

Dans le DataStore, une donnée est une structure C++. Les types pris en charge par les checkpoints deviennent un fichier `<clé>.json`. Les exemples ci-dessous ont la forme exacte écrite par `core/checkpoint/checkpoint_types.cpp` ; les valeurs sont inventées.

**Conventions communes à tous les types :**
- les coordonnées sont en **pixels de pleine résolution** ;
- x va vers la droite, y vers le bas ;
- un point s'écrit `[x, y]`.

#### `Tiles` (clé `tiles`) : la liste des tuiles

Une fiche par tuile, **sans pixels**. Les pixels restent dans les fichiers. C'est ici qu'est faite la correspondance **identifiant ↔ fichier ↔ case** : `id`, `source`, `row` et `column`. Les voisines sont données par identifiant, `-1` s'il n'y en a pas.

```json
[ { "id": 0, "source": "D:/oeuvre/tuiles/2_no filter.tif", "row": 0, "column": 0,
    "tiff": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/pyramids/2_no filter_3f1c9a07_pyramid.tif",
    "width": 9000, "height": 7000, "type": 18, "observedMaximum": 65535.0, "effectiveBitDepth": 16,
    "left": -1, "right": 1, "top": -1, "bottom": 2 } ]
```

- `id` = rang de la tuile dans l'ordre ligne par ligne, puis colonne par colonne. **C'est le seul identifiant de tuile du pipeline** : `tileIdA` / `tileIdB` des paires, `tileId` des positions, etc.
- `row`, `column` : la case, à partir de 0, fixée par `import` (liste `tiles`, nom du fichier ou ordre des noms).

C++ : `DataNs::TileList` = `std::vector<std::shared_ptr<DataNs::TileClass>>` (`core/data/tile.h`).

#### `PairMatches` (clé `matches`) : le décalage entre deux voisines

Une entrée par paire de voisines, de A vers sa voisine de droite ou du dessous B.

```json
[ { "tileIdA": 0, "tileIdB": 1, "direction": "right", "source": "automatic",
    "pointsInA": [ [8100.0, 512.0], [8230.5, 3010.0] ],
    "pointsInB": [ [ 101.2, 530.1], [ 231.6, 3028.0] ],
    "confidenceScores": [0.98, 0.95],
    "translationX": 7998.9, "translationY": -18.1 } ]
```

- `pointsInA[i]` correspond à `pointsInB[i]`.
- `(translationX, translationY)` = position du coin haut-gauche de B dans le repère de A, environ `pointsInA[i] − pointsInB[i]`.
- C'est la translation qu'utilisent `absolute-pos` et `intensity-correction`. Les points servent au contrôle.

C++ : `std::vector<DataNs::PairMatches>` (`core/data/algorithm_types.h`).

#### `Positions` (clé `positions`) : où placer chaque tuile

```json
[ { "tileId": 0, "position": [0.0, 0.0],     "rotationRadians": 0.0 },
  { "tileId": 1, "position": [7998.9, -18.1], "rotationRadians": 0.0 } ]
```

- `position` = coin haut-gauche de la tuile dans le repère de la mosaïque.
- La tuile de référence est en (0, 0). Les autres peuvent avoir des coordonnées négatives.
- `tileId` est l'`id` de la tuile (`TileClass::getId()`), comme dans `PairMatches`.
- La rotation vaut toujours 0 : `absolute-pos` ne calcule que des translations.

C++ : `std::vector<DataNs::TilePositionData>`.

#### `PairResiduals` (clé `pairResiduals`) : l'écart de chaque paire après ajustement

```json
[ { "tileIdA": 0, "tileIdB": 1, "residual": [-1.16, 3.78], "residualNorm": 3.95 } ]
```

- `residual` = translation mesurée − (position B − position A) ajustées, en pixels.
- Un grand résidu indique une mesure en contradiction avec les autres. Sans boucle dans la grille, il vaut 0.
- `tileIdA` et `tileIdB` sont les `id` numériques, comme dans `PairMatches`.

C++ : `std::vector<DataNs::PairResidual>`.


#### `IntensityCorrection` (clé `intensityCorrection`) : la luminosité de chaque tuile

```json
{ "tileGains": [1.04, 0.97, 1.0, 0.99], "fieldStrength": -0.12, "isolatedTileIndices": [], "disconnectedComponents": [] }
```

- `tileGains[i]` est la luminosité relative de la i-ème tuile de `tiles`. Pour la corriger, on **divise** ses pixels par le gain, et aussi par `exp(fieldStrength · r²)`, l'assombrissement vers les bords.
- Une tuile listée dans `isolatedTileIndices` ne se corrige pas.

C++ : `DataNs::IntensityCorrection` (`core/data/algorithm_types.h`).

#### `Territories` (clé `territories`) : quelle tuile fournit quels pixels

```json
[ { "tileIndex": 0, "polygons": [ [ [0, 0], [8650, 0], [8641, 6800], [0, 6800] ] ], "holes": [ [] ], "artworkMask": "territories_0_artwork.png" } ]
```

- `tileIndex` est la place de la tuile dans `tiles`.
- Les polygones sont en pixels entiers de la mosaïque, dans un repère décalé pour que le coin le plus petit soit en (0, 0).
- Les bords entre territoires **sont** les seamlines.
- Produit par `graphcut` ou par `dynamic-programming-dijkstra` (#137). Ce dernier découpe ses polygones par blocs de 512 pixels : un territoire y compte plusieurs polygones adjacents, dont l'union est la zone de la tuile.

C++ : `std::vector<DataNs::TileTerritory>`.

#### `VerificationReport` (clé `verificationReport`) : rapport de vérification finale

Un objet JSON contenant les dimensions, écarts, rapports largeur/hauteur et métadonnées comparées de l'image de référence et du TIFF reconstruit. Les pixels et les DPI/PPI ne sont pas comparés.

C++ : `DataNs::VerificationReport` (`core/data/verification_report.h`).
#### `Seamlines` (clé `seamlines`) : le tracé de chaque couture

```json
[ { "tileIdA": 0, "tileIdB": 1, "direction": "right", "points": [ [8650.0, 0.0], [8649.0, 1.0], [8647.0, 2.0] ] } ]
```

- Une entrée par paire de voisines, de A vers sa voisine de droite ou du dessous B.
- `points` : le chemin de la couture, pixel par pixel, en pleine résolution et dans le repère entier normalisé de la mosaïque (`computeMosaicCorners`, origine en `(0, 0)`), comme les territoires.
- Produit par `dynamic-programming-dijkstra`, en plus de `territories` ; aucun step ne le lit. `graphcut` ne produit pas de `seamlines` : ses coutures sont les bords des territoires.

C++ : `DataNs::Seamlines` = `std::vector<DataNs::Seamline>` (`core/data/algorithm_types.h`).

#### `Mosaic` (clé `mosaic`) : la mosaïque assemblée, sur disque

```json
{ "imagePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_image.tif",
  "provenancePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_provenance.tif",
  "maskPath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_mask.tif",
  "canvasSize": [17400, 6810] }
```

- Les pixels ne sont **jamais** dans le DataStore : seulement les chemins de trois TIFF tuilés pleine résolution, de `canvasSize` pixels, écrits bloc par bloc ([core/TiledTiffWriter.md](core/TiledTiffWriter.md)).
- `imagePath` : RGB 16 bits. `provenancePath` : 16 bits, l'`id` de la tuile d'où vient chaque pixel. `maskPath` : 8 bits, 255 = pixel valide (la provenance n'a pas de sens là où le masque vaut 0).
- Le repère est celui des territoires : coin le plus petit en (0, 0).

C++ : `DataNs::Mosaic` (`core/data/algorithm_types.h`). `DataNs::CompositeBlock`, au même endroit, est le format d'**un** bloc en mémoire, le temps de l'écrire ; il ne passe pas par le DataStore.

#### Les deux fichiers du moteur

`manifest.json`, un par step, sert à décider si le checkpoint est encore valable :

```json
{ "step": "import",
  "formatVersion": 0,
  "parameters": [ { "valueType": "string", "name": "path", "value": "D:/oeuvre/tuiles" }, … ],
  "inputs": { "importMetadataVersion": 1, "files": [ ["t_C00_R00.tif", 145000000, 133456789012345678, true], … ] },
  "outputs": [ { "key": "tiles", "dataType": "Tiles" } ],
  "result": { "tiles": 6 },
  "complete": true }
```

`run.json` contient le script complet, plus l'état du run. Le front pourra s'en servir pour afficher l'avancement :

```json
{ "pipeline": { "steps": [ … ] },
  "run": { "status": "running", "completedSteps": ["import", "phase-correlation"],
           "skipCompletedSteps": true, "startFromStep": "", "checkpointDirectory": "output/checkpoints" } }
```

`status` vaut `idle`, `running`, `paused`, `failed` ou `completed`.

---

## 5. Du JSON à l'image reconstruite

Les JSON ci-dessus **décrivent** la mosaïque, ils ne la contiennent pas. Pour obtenir l'image, il faut un step d'assemblage, puis un step d'export. Les deux sont sur `main` : `fusion` puis `export`.

Ce que fait l'assemblage (`fusion`, [FusionStep.md](steps/FusionStep.md)), pour chaque bloc de 512 × 512 de la mosaïque :

1. pour chaque tuile qui touche le bloc, placée à sa `position` après le même décalage que `graphcut` (coin le plus petit vers (0, 0)), dessiner son **territoire** sur le bloc ;
2. lire dans son TIFF pyramidal **seulement** la partie qui tombe dans le bloc (`readRegion`) ;
3. corriger sa luminosité : diviser par `tileGains[i] · exp(fieldStrength · r²)` (`BrightnessEqualizationNs::OutputClass::correctRegion`, `algorithms/brightness_equalization/output.h`) ;
4. copier ses pixels sous le masque du territoire ;
5. écrire le bloc sur disque, puis passer au suivant : la mosaïque n'est jamais entière en mémoire (§6).

L'assemblage écrit chaque bloc **dès qu'il est calculé**, avec `IONs::TiledTiffWriterClass`, dans trois TIFF tuilés (image, provenance, masque). Il ne range dans le DataStore que leur description, `mosaic` (§4). L'export publie ensuite l'image sous le nom `mosaic.tif`.

Où en est-on :

- **Assemblage** : step `fusion` sur main ([FusionStep.md](steps/FusionStep.md)). Pas de fondu le long de la couture.
- **Export** : step `export` sur main ([ExportStep.md](steps/ExportStep.md)).
- **Contrat entre les deux** : l'assemblage fournit la clé `mosaic` (`DataNs::Mosaic`). Son `imagePath` est un TIFF tuilé RGB 16 bits de `canvasSize` pixels ; l'export le contrôle puis le copie (temporaire puis renommage). Il ne publie ni la provenance ni le masque. Aucune image entière ne passe par la mémoire, ni dans l'assemblage, ni dans l'export.

---

## 6. La mémoire : pourquoi on en parle autant

### C++ n'a pas de ramasse-miettes

Contrairement à Java, Python ou C#, **C++ n'a pas de garbage collector**. En C, on libère à la main avec `free`. En C++ moderne, on ne libère pas non plus à la main, mais pour une autre raison : le **RAII**.

Une ressource (mémoire, fichier, thread) appartient à un objet, et elle est libérée **au moment exact où l'objet est détruit**, en général à la fin du bloc `{ }` où il a été créé.

```cpp
{
    cv::Mat image = cv::imread(chemin);   // les pixels sont alloués ici
    traiter(image);
}                                         // ... et libérés ici, automatiquement
```

- `cv::Mat`, `std::vector` et `std::string` libèrent leur mémoire dans leur destructeur.
- `std::unique_ptr` et `std::shared_ptr` remplacent `new` et `delete`.
- Les règles du projet sont dans [CONVENTIONS.md §11.6](CONVENTIONS.md#116-mémoire).

Le RAII dit **quand** la mémoire est libérée. Il ne dit pas **combien** on en utilise en même temps, et c'est là le vrai problème du projet.

### Le vrai problème : la taille des images

Une tuile en 16 bits couleur occupe 6 octets par pixel : une tuile de 100 millions de pixels pèse donc 600 Mo en mémoire, et une œuvre en compte des dizaines. **On ne peut pas charger toutes les tuiles, ni la mosaïque entière.** D'où les règles de conception :

- **Une fiche de tuile ne contient aucun pixel** (`TileClass`). Les pixels restent sur disque.
- **Une ou deux tuiles en mémoire à la fois**, jamais toutes : `import`, `intensity-correction` et `graphcut` respectent cette règle.
- **Le TIFF pyramidal** : à l'import, chaque image est réécrite en blocs de 512 × 512 pixels, à 4 résolutions (1, 1/2, 1/4, 1/8). `IONs::PyramidalTiffReaderClass::readRegion` permet de lire **un rectangle à un niveau donné**, sans charger le reste ([core/PyramidalTiff.md](core/PyramidalTiff.md)).
- **Travailler en résolution réduite** quand c'est possible : `level` de `phase-correlation`, réduction 1/8 de `intensity-correction`, `scale` de `graphcut`.

### À quoi sert `MemoryScopeClass`

`MemoryNs::MemoryScopeClass` (`core/memory/memory_scope.h`) **ne gère pas la mémoire : il la mesure.** Placé dans un bloc de code, il relève la mémoire du processus (avant, pic, après) et l'écrit dans le compte rendu du step. Il sert à vérifier les règles ci-dessus sur de vraies œuvres.

### Points d'attention sur la mémoire

- **`phase-correlation`, `sift`, `intensity-correction` et `dynamic-programming-dijkstra`** passent par `TilePixelReaderClass` / `IONs::readTileLevel` (le cache pyramidal réduit ou la lecture par régions au niveau 0).
- **`graphcut`** relit encore les images sources complètes pour son prétraitement (`ImagePretreatmentClass::readSmallFloat`), et alloue une carte de provenance de la taille de la mosaïque (1 octet/pixel) ; `dynamic-programming-dijkstra` attribue les pixels bloc par bloc.
- `MemoryScopeClass` n'est pas encore activé dans les steps.

---

## 7. Les algorithmes

| Algorithme | À quoi il sert | Comment il marche, en bref | État | Doc |
|---|---|---|---|---|
| Estimation du recouvrement (`OverlapEstimationNs`) | trouver le vrai recouvrement d'une paire avant l'appariement fin | corrélation de phase grossière sur les bandes communes, d'où un décalage au pixel près | ✅ utilisé par les trois steps d'appariement, et step `overlap-estimation` | [OverlapEstimation.md](algorithms/stitching/overlap_estimation/OverlapEstimation.md) |
| Corrélation de phase (`PhaseCorrelationNs`) | décalage précis entre deux tuiles | dans le domaine de Fourier, un décalage devient un déphasage : le pic de la corrélation donne la translation, affinée au sous-pixel, puis contrôlée sur des petits patchs (NCC) | ✅ step `phase-correlation` | [PhaseCorrelation.md](algorithms/stitching/phase_correlation/PhaseCorrelation.md) |
| SIFT (`SiftNs`) | apparier des points remarquables | détecte des points caractéristiques dans les deux bandes, compare leurs descripteurs, garde les paires nettes (test de Lowe) ; translation = médiane | ✅ step `sift` | fiche du step : [SiftStep.md](steps/SiftStep.md) |
| LightGlue (`LightGlueNs`) | apparier des points par réseau de neurones | un modèle ONNX détecte et apparie les points ; on garde les paires de score ≥ 0,9 ; translation = médiane | ✅ step `lightglue` | fiche du step : [LightGlueStep.md](steps/LightGlueStep.md) |
| Vote 2D (`RejectionNs::VoteRejectorClass`) | éliminer les faux appariements | chaque paire de points vote pour une translation dans une grille ; on garde la case la plus votée, puis on affine par médianes successives | ✅ step `vote-2d` | [Vote2D.md](algorithms/rejection/vote_2d/Vote2D.md), [Vote2DStep.md](steps/Vote2DStep.md) |
| Solveur de positions (`PositioningNs::solveRelativePositions`) | placer toutes les tuiles d'un coup | chaque paire donne une équation `position B − position A = translation` ; moindres carrés pondérés par la confiance de chaque paire, rendus robustes (Huber), les paires contradictoires étant retirées ; une tuile sans paire est posée sur la grille nominale | ✅ step `absolute-pos` | [AbsolutePosStep.md](steps/AbsolutePosStep.md) |
| Égalisation de luminosité (`BrightnessEqualizationNs`) | égaliser la luminosité entre tuiles | compare les pixels des recouvrements réduits à 1/8 (après masquage de saturation) ; moindres carrés robustes par composante pour trouver un gain par tuile et un champ d'éclairage commun | ✅ step `intensity-correction` (appliqué par `fusion` et `dynamic-programming-dijkstra`) | [BrightnessEqualization.md](algorithms/brightness_equalization/BrightnessEqualization.md) |
| Graph cut (`GraphCutNs`) | couture entre les tuiles | la coupe de graphe d'OpenCV cherche la frontière où les deux tuiles se ressemblent le plus, paire par paire ; on en tire les territoires | ✅ step `graphcut` | [GraphCutStep.md](steps/GraphCutStep.md) |
| DP / Dijkstra (`DynamicProgrammingDijkstraNs`) | couture, autre méthode | carte de coût sur le recouvrement (gradients, différences de couleur), puis chemin de coût minimal avec réseau global des jonctions 2×2 (`junctions.h`) : programmation dynamique, Dijkstra, ou DP puis Dijkstra dans un couloir | ✅ step `dynamic-programming-dijkstra`, qui produit `seamlines` et `territories` (lus par `fusion`) ; algorithme testé dans `tests/seamline/` | [dp-dijkstrat.md](steps/dp-dijkstrat.md) (step) |
| Ancien positionneur (`PositioningNs::computeTilePositions`) | ancienne chaîne complète SIFT → vote → moindres carrés | — | ⚠️ code mort : appelé par aucun step ni aucun test | — |

---

## 8. Compilation et CI

- **Compiler** : [BUILD.md](BUILD.md). Dépendances obligatoires : OpenCV 4 avec `dnn`, libtiff, libjpeg, Qt 6 (`Widgets`, `Concurrent`, `Gui` et plugin `qtimageformats`), nlohmann_json (téléchargé par CMake s'il manque), ONNX Runtime (NuGet sous Windows, `-DONNXRUNTIME_ROOT` sous Linux/macOS) et GoogleTest (sauf avec `-DBUILD_TESTING=OFF`).
- **Cibles** : `kikirpa_backend` (bibliothèque : moteur, steps, algorithmes), `kikirpa_frontend` (bibliothèque Qt), `stitching` (l'exécutable : interface graphique sans argument, pipeline avec `--pipeline`) et les exécutables de tests.
- **Tests** : `ctest --preset <preset>` (~694 tests GoogleTest + CTest, rangés par dossier dans `tests/`). Dans `tests/frontend/`, les 15 cibles exécutables portent toutes un label (`14` en `unit` et `test_frontend_pipeline_worker` en `integration`).

La CI tourne sur chaque push et chaque PR (`.github/workflows/ci.yml`) :

| Job | Ce qu'il vérifie |
|---|---|
| Build and test | compilation et tests sous Ubuntu 24.04 (paquets `apt`) |
| Build and test (Windows) | compilation et tests sous Windows avec MSVC (preset `windows-aqt`) |
| clang-tidy | règles de style et de qualité, **seulement sur les fichiers C++ modifiés** par une PR. Sur un push vers `main`, il n'y a rien à comparer : le job passe sans rien analyser |

Les tests sont lancés avec `-L "unit|integration"` : les 15 cibles exécutables de `tests/frontend/` portent toutes un label (`14` en `unit` et `test_frontend_pipeline_worker` en `integration`) et tournent donc en CI. `release.yml` produit les archives Linux et Windows quand on pousse un tag `v*`. Il n'y a pas encore de devcontainer (GitHub Codespaces).

---

## 9. Le frontend

### Ce qu'il y a sur main

L'interface est compilée dans `kikirpa_frontend` (`30` fichiers `.cpp` dans `src/frontend/`), et ouverte par `stitching` lancé sans argument. On y trouve :
- la page d'accueil (`HomePage`, projets récents avec suppression, ouverture/reprise `.kikproj`) et le modèle de projet (`ProjectSetupModelClass`, qui produit le script du pipeline avec `createBackendScript`) ;
- la grille du projet, les 4 onglets du panneau droit (**Grille, Chaîne, Paire, Calques**), le panneau de journal, le canevas interactif (zoom, contours des tuiles, superposition de calques, seamlines) et le mode export (TIFF 16/8 bits et JPEG).

Fichier par fichier : [CARTE_ARCHITECTURE.md §4](CARTE_ARCHITECTURE.md#frontend--interface-graphique).

**L'interface pilote le vrai calcul** : `PipelineRunnerClass` crée un thread de travail, où `PipelineWorkerClass` construit le pipeline depuis le script (jusqu'à `fusion` et `export`) et l'exécute, avec pause, arrêt, reprise depuis `<checkpoints>/run.json`, relance depuis une étape choisie et rendu d'aperçu à partir de `mosaic_image.tif` (via le plugin `qtimageformats` obligatoire).

Limites connues :
- certains boutons secondaires restent à compléter (par exemple la comparaison A/B de l'onglet d'assemblage).

### Comment le brancher au backend

Tout ce qu'il faut existe déjà côté backend :

| Le front veut… | Il utilise |
|---|---|
| construire le pipeline à partir des choix de l'utilisateur | `FrontendNs::pipelineToJson`, puis `PipelineNs::buildPipeline` (les erreurs de configuration arrivent en `std::invalid_argument`, à afficher) |
| connaître les steps et leurs paramètres pour les proposer | `PipelineNs::getRegisteredStepNames()`, puis `createStep(nom)->getConfigJson()` |
| lancer sans geler la fenêtre | `PipelineRunnerClass` et `PipelineWorkerClass`, qui exécutent `pipeline.run(logger)` dans un thread de travail |
| afficher le journal | le `logger` reçoit chaque message (`Step 2/7 OK …`). Il est appelé **depuis le thread de travail** : passer par un signal Qt en connexion différée pour mettre à jour l'interface |
| mettre en pause | `pipeline.requestPause()`, sans risque depuis le thread de l'interface. La pause est prise entre deux steps et l'état est sauvegardé |
| reprendre | relancer le pipeline en réutilisant les checkpoints; les steps déjà terminés sont ignorés |
| annuler l'exécution | `PipelineRunnerClass::cancelRun()` demande un arrêt propre après l'étape courante; contrairement à la pause, l'interface ne propose pas de reprise depuis cet état |
| repartir d'un step | `RunState` : `checkpointDirectory`, `startFromStep`, `skipCompletedSteps` |
| afficher l'avancement et l'état sauvegardé | `run.json` (`status`, `completedSteps`), réécrit après chaque step |
| afficher les résultats | **après** la fin de `run()`, `pipeline.getDataStore()`, ou à tout moment les `<clé>.json` des checkpoints. Le DataStore n'est pas protégé contre les accès concurrents : ne pas le lire pendant le run |
| dessiner la vraie seamline | les polygones de `territories` : leurs bords sont les coutures |
| dessiner le placement des tuiles | `positions` et les dimensions de chaque tuile (`tiles`) |

C'est ce que fait #132 (`src/frontend/pipeline_worker.cpp`). La reprise y suit la ligne de commande : `setScriptPath(<checkpoints>/run.json)` avant `run()`, puis relire `completedSteps` dans ce fichier pour reprendre (voir `prepareRunState` dans `src/main.cpp`). La pause est donc la voie à utiliser pour interrompre un assemblage et le reprendre depuis l'interface ensuite.

---

## 10. Ce qui reste à faire ou à chercher

À faire, sur une base connue :

- **Fusion** : fondu progressif (feathering / multiband) le long des coutures, si besoin.
- **La reprise** : refaire un step dont un fichier de sortie a disparu, au lieu d'échouer à chaque relance ; ne laisser sortir de `run()` aucune exception levée par un checkpoint.
- **Lire le TIFF pyramidal par régions** dans `graphcut` (`ImagePretreatmentClass`), qui relit encore les sources complètes (§6).

À chercher ou à décider :

- **Les rotations** : le pipeline suppose des tuiles seulement translatées.
- **Le calage local** : corriger des déformations à l'intérieur des tuiles, au-delà d'une translation globale.
- **Le format et l'organisation de l'export** : export en TIFF pyramidal (le profil ICC est déjà conservé en TIFF 16/8 bits et JPEG, tandis que la résolution physique TIFF n'est conservée qu'en TIFF 16 bits).
- **Le comportement sur de vraies œuvres** : temps, mémoire mesurée avec `MemoryScopeClass`, qualité des coutures.

---

## 11. Petit lexique

| Terme | Sens dans le projet |
|---|---|
| tuile | une des images de départ |
| recouvrement | la bande commune à deux tuiles voisines |
| appariement | mesure du décalage entre deux voisines |
| translation | décalage `(x, y)` de B par rapport à A, en pixels |
| aberrant (outlier) | point apparié à tort |
| position | coin haut-gauche d'une tuile dans la mosaïque |
| gain | luminosité relative d'une tuile |
| seamline | ligne de couture entre deux tuiles |
| territoire | partie de la mosaïque dont les pixels viennent d'une tuile donnée |
| step | une étape du pipeline (une classe qui hérite de `StepClass`) |
| DataStore | le casier où les steps échangent leurs données |
| checkpoint | les sorties d'un step sauvées sur disque, pour reprendre |
| TIFF pyramidal | une image stockée en blocs, à plusieurs résolutions |
