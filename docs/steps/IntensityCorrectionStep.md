# IntensityCorrectionStep

`StepsNs::IntensityCorrectionStepClass`, enregistré sous `intensity-correction`, estime la luminosité relative des tuiles dans leurs zones de recouvrement. Il réutilise `BrightnessEqualizationNs::BrightnessEqualizerClass` et ne modifie aucun pixel des sources. Les gains et le champ d'éclairage sont appliqués ensuite, à l'assemblage ou par `dynamic-programming-dijkstra`.

Code : `steps/intensity_correction_step.h` / `.cpp`. Version de la PR #72 (Amory707), qui remplace celle de la PR #80.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Entrée | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `phase-correlation`, `sift`, `lightglue`, `vote-2d` ou `manual-matches` |
| Entrée | `positions` | `Positions` | `std::vector<DataNs::TilePositionData>` | `absolute-pos` |
| Sortie | `intensityCorrection` | `IntensityCorrection` | `DataNs::IntensityCorrection` | `dynamic-programming-dijkstra`, `fusion` |

- **Lit** dans `tiles` l'ordre des tuiles, leurs dimensions en pleine résolution et le chemin de chaque image source, lue une à la fois (voir « Lecture et mémoire »).
- **Lit** dans `matches` les identifiants `tileIdA` et `tileIdB`, puis dans `positions` les positions globales ajustées. La translation de chaque paire est recalculée par `positionB - positionA` ; la translation brute des matches ne sert plus à l'échantillonnage.
- **Écrit** `intensityCorrection`. Le type est déclaré dans `core/data/algorithm_types.h` et contient :
  - `tileGains` : un gain par tuile, dans le même ordre que `tiles` ;
  - `fieldStrength` : force `c` du champ d'éclairage commun, 0 avec la méthode `gain` ;
  - `isolatedTileIndices` : indices des tuiles sans recouvrement exploitable ;
  - `disconnectedComponents` : composantes connexes distinctes (dont l'échelle relative entre elles n'est pas mesurable).

`getOutput()` renvoie `IntensityCorrectionOutput`, dont le champ `correction` contient la même correction. `getResult()` contient `method`, `tileCount`, `pairCount`, `isolatedTiles` et `disconnectedComponents`, ou `error` en cas d'échec.

Le step ne relance aucun matcher et ne recalcule pas les positions : les translations des paires viennent uniquement de `positionB - positionA`. Les aberrants doivent être rejetés en amont.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `method` | string | `gain-and-field` | `gain` : un gain par tuile ; `gain-and-field` : gains et champ commun |
| `blurSigma` | float | 1.5 | flou avant estimation, en pixels réduits |
| `borderMargin` | int | 40 | marge exclue aux bords, en pixels pleine résolution |
| `lowThreshold` | float | 0.03 | luminance minimale retenue |
| `highThreshold` | float | 0.97 | luminance maximale retenue |
| `iterationCount` | int | 6 | itérations de moindres carrés robustes |
| `huberThreshold` | float | 1.5 | seuil de Huber |
| `gaugeWeight` | float | 1000 | poids de la jauge des gains |

`StepClass::importConfig()` contrôle les noms et les types. Le step refuse une `method` inconnue ; l'algorithme valide le domaine des autres paramètres.

La saturation et la luminance sont calculées avec la profondeur utile déclarée à l'import pour chaque tuile. En l'absence de déclaration, le maximum est celui du stockage, 255 pour un TIFF 8 bits et 65535 pour un TIFF 16 bits.

La réduction n'est pas un paramètre : l'algorithme réduit chaque tuile d'un facteur `reductionFactor = 8` (`1 << ANALYSIS_LEVEL`) après détection de saturation à pleine résolution.

## Convention des gains

`tileGains[i]` représente la **luminosité relative** de la tuile. Pour corriger une tuile, il faut **diviser** les pixels par son gain, et non les multiplier. Par exemple, si B est 25 % plus lumineuse que A, le rapport `gainB / gainA` vaut environ 1.25.

La jauge du modèle centre la moyenne géométrique des gains estimés sur 1. Les gains publiés incluent aussi la conversion vers une échelle commune si la proportion de la plage de stockage utilisée diffère selon les tuiles. Cette conversion permet à la fusion et au calcul des coutures d'appliquer les gains directement aux pixels lus. Quand cette proportion est la même pour toutes les tuiles, les gains restent ceux du modèle.

Pour la méthode `gain-and-field`, on divise aussi par `exp(fieldStrength * r²)`, avec le rayon normalisé défini par l'algorithme.

Les tuiles isolées gardent un gain de 1. Le consommateur doit les laisser non corrigées, y compris pour le champ d'éclairage : `isolatedTileIndices` sert à les identifier.

## Lecture et mémoire

Lorsque la tuile possède un cache pyramidal (`!tile.getTiff().empty()`), le step lit la pleine résolution **bande par bande** via `IONs::TilePixelReaderClass::readRegion(0, ...)` (en cas d'échec ou sans cache, il retombe sur `IONs::readTileLevel(tile.getSource(), {}, 0)`). `PreparationClass::reduceTile()` calcule la luminance (`computeLuminance` avec `effectiveBitDepth`) et détecte la saturation par canal **à pleine résolution** avant la réduction 1/8 et le flou gaussien masqué : aucune tuile entière n'est gardée en mémoire après sa réduction, seules les luminances et masques réduits de toutes les tuiles sont conservés.

Chaque recouvrement conserve au maximum 10 000 échantillons, sélectionnés de façon déterministe par échantillonnage réservoir (`maxSamplesPerPair = 10000`). La profondeur utile est explicite : le type OpenCV `CV_16U` ne permet pas de distinguer à lui seul une donnée 12, 14 ou 16 bits.

Les pixels arrivent **en RGB** — `BrightnessEqualizerClass` applique les poids RGB de luminance et ne dépend pas de `PhaseCorrelationStepClass`.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `error`, si :

- un paramètre a un mauvais type ou si `method` est inconnue ;
- `tiles`, `matches` ou `positions` manque dans le DataStore, ou une tuile appariée est absente de `positions` ;
- une image est illisible ;
- une paire de `matches` désigne une tuile inconnue : **tout le step échoue**, la paire n'est pas simplement ignorée ;
- l'estimation est impossible (moins de 2 tuiles, aucune paire exploitable, paramètre hors domaine).

Les composantes de tuiles qui ne se recouvrent pas sont résolues séparément. Le résultat les signale dans `disconnectedComponents` : leur niveau relatif entre composantes n'est pas mesurable.

En cas d'échec, le step ne touche pas au DataStore. Une `intensityCorrection` écrite par une exécution précédente y reste.

## Checkpoint (`intensityCorrection.json`)

Le type `IntensityCorrection` est sérialisé avec les autres types du pipeline, dans `pipelineTypes()` (`core/checkpoint/checkpoint_types.cpp`) :

```json
{ "tileGains": [0.98, 1.02, 1.01, 0.99], "fieldStrength": -0.04, "isolatedTileIndices": [], "disconnectedComponents": [] }
```

Les valeurs de cet exemple sont inventées. Le chargement relit ces quatre champs (`disconnectedComponents` optionnel pour la compatibilité ascendante) sans contrôler les valeurs.

## Exemple JSON

À placer après `absolute-pos` (qui produit `positions`) :

```json
{
  "name": "intensity-correction",
  "parameters": [
    { "valueType": "string", "name": "method", "value": "gain" }
  ]
}
```

Les autres paramètres gardent leur valeur par défaut.

## Tests

`tests/intensity_correction/test_intensity_correction.cpp`, 8 tests (`IntensityCorrectionStepTest.*`) :

- l'enregistrement sous son nom ;
- un gain connu retrouvé ;
- des gains centrés sur 1 ;
- les refus : méthode inconnue, `matches` absent, identifiant de tuile inconnu, paramètre de l'algorithme invalide ;
- l'enchaînement avec `dynamic-programming-dijkstra`.

La sauvegarde et la relecture du type `IntensityCorrection` sont vérifiées par `tests/core/test_reprise.cpp` (`Reprise.TypesDuPipeline`), sans passer par le step.

```sh
ctest --preset windows-aqt -R IntensityCorrectionStepTest
```
