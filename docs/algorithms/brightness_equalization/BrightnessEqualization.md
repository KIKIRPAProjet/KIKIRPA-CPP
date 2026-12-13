# BrightnessEqualizerClass — égalisation de luminosité entre tuiles

Port C++ du notebook `egalisation_gain_champ_final.ipynb` (méthodes A et B), organisé comme la corrélation de phase en trois modules :

```
include/backend/algorithms/brightness_equalization/     namespace BrightnessEqualizationNs
├── brightness_equalizer.h            header façade (le pipeline inclut aussi preparation.h et output.h directement)
├── brightness_equalization_types.h   structures échangées entre les modules
├── preparation.h                     1. luminances réduites
├── algorithm.h                       2. échantillons, moindres carrés, bilan
└── output.h                          3. correction des tuiles, rapport
src/backend/algorithms/brightness_equalization/
├── brightness_equalizer.cpp          enchaîne les 3 modules
├── preparation.cpp
├── algorithm.cpp
└── output.cpp
tests/brightness_equalization/
├── test_brightness_equalization.cpp
└── test_region_correction.cpp
```

Seule dépendance : **OpenCV** (`core`, `imgproc`).

---

## 1. À quoi ça sert

Deux tuiles voisines ne sont pas exposées exactement de la même façon (puissance des lampes, exposition, vignetage). Dans le recouvrement, la fonction de coût de la seamline voit alors un écart partout, et la couture devient visible en une marche de luminosité.

L'égalisation corrige **uniquement la différence entre les tuiles**, jamais l'œuvre elle-même :

- **méthode A, gain global** : un facteur par tuile, résolu pour toute la grille à la fois (Brown & Lowe, 2007) ;
- **méthode B, gain + champ d'éclairage** : la méthode A, plus un assombrissement vers les bords `exp(c · r²)`, commun à toutes les tuiles.

La correction est une **multiplication pure par un champ lisse** : aucun filtre, le grain et les craquelures ne changent pas.

---

## 2. Interface

```cpp
namespace BrightnessEqualizationNs {
    class BrightnessEqualizerClass {
        public:
            explicit BrightnessEqualizerClass(const Parameters& initialParameters = {});
            ReducedTile reduceTile(const cv::Mat& tile) const;                              // 1. une tuile à la fois
            ReducedTile reduceTile(const cv::Mat& reducedImage, cv::Size fullSize) const;   //    ou depuis un niveau de pyramide
            std::optional<EqualizationResult> estimate(const std::vector<ReducedTile>& tiles,      // 2. gains A, gains + champ B,
                                                       const std::vector<NeighbourPair>& pairs);   //    bilan
            const std::string& getFailureReason() const;
            static cv::Mat correctTile(const cv::Mat& tile, const EqualizationResult& result, int tileIndex,   // 3.
                                       CorrectionMethod method);
            static std::vector<NeighbourPair> buildPairsFromPositions(const std::vector<cv::Point2d>& positions,
                                                                      const std::vector<std::pair<int, int>>& neighbours);
    };
}
```

Le module expose aussi directement `PreparationClass::reduceTile(cv::Size fullSize, const RegionReader& readRegion, const Parameters& parameters)` pour réduire une grande tuile par bandes horizontales sans la charger entièrement en mémoire.

Utilisation type, **une tuile en mémoire à la fois** :

```cpp
BrightnessEqualizerClass equalizer;
std::vector<ReducedTile> reducedTiles;
// Les canaux doivent arriver en RGB : les poids de la luminance ne sont pas symétriques, et du BGR donnerait au
// rouge le poids du bleu, sans erreur. Dans le pipeline, les pixels viennent de `IONs::readTileLevel`, qui rend
// déjà du RGB ; ici c'est `cv::imread` qui les lit, donc en BGR, et il faut les remettre dans l'ordre.
for (const auto& path : paths) {
    cv::Mat tile = cv::imread(path, cv::IMREAD_UNCHANGED);
    if (tile.channels() == 3) cv::cvtColor(tile, tile, cv::COLOR_BGR2RGB);     // le gris n'a rien à échanger
    if (tile.channels() == 4) cv::cvtColor(tile, tile, cv::COLOR_BGRA2RGBA);
    reducedTiles.push_back(equalizer.reduceTile(tile));
}

// Translations du stitching : coin haut-gauche de B dans le repère de A (Matches::translationX, translationY de la
// corrélation de phase), ou positions globales (TilePositionData) converties par buildPairsFromPositions
const auto result = equalizer.estimate(reducedTiles, pairs);
if (!result) { /* result["error"] = equalizer.getFailureReason() */ return; }
const std::string report = OutputClass::buildReport(*result);   // pour le journal

// Pas de conversion ici : `correctTile` applique le même facteur aux trois canaux et recopie l'alpha, donc
// l'ordre lui est indifférent — la tuile relue en BGR est réécrite en BGR par `cv::imwrite`.
for (int tileIndex = 0; tileIndex < tileCount; ++tileIndex) {
    const cv::Mat corrected = BrightnessEqualizerClass::correctTile(cv::imread(paths[tileIndex], cv::IMREAD_UNCHANGED),
                                                                    *result, tileIndex, CorrectionMethod::GainAndField);
    cv::imwrite(outputPaths[tileIndex], corrected);
}
```

- **Entrées** : tuiles 8 ou 16 bits, gris ou couleur **en RGB / RGBA**, l'ordre que rend `IONs::readTileLevel` (depuis le 24/11/2026 ; c'était le BGR de `cv::imread` avant). L'ordre compte : les poids de la luminance ne sont pas symétriques. Tailles éventuellement différentes. Les paires sont les voisins directs (droite, dessous) ; leur translation vient du stitching (aucun recalage n'est refait ici).
- **`estimate`** : vide si les entrées sont invalides (moins de 2 tuiles, tuile vide, indice hors limites) ou si aucune paire n'a d'échantillon ; `getFailureReason()` donne la raison.
- **`correctTile`** : tuile entière 8 ou 16 bits → **16 bits** (8 bits × 257, comme le notebook) ; flottant → même type. Même facteur sur les 3 canaux couleur (teinte conservée), canal alpha recopié.
- **`OutputClass::correctRegion(region, {origine, taille de la tuile}, gain, c)`** : la même correction sur une **région** seulement, r² étant calculé dans le repère de la tuile entière ; corriger région par région redonne exactement `correctTile`. C'est ce qu'utilise `fusion`, qui ne lit d'une tuile que la partie qui tombe dans un bloc. `OutputClass::correctRegionWithClipping(...)` retourne en plus un `CorrectedRegion` contenant `clippedMask` (pixels dont au moins un canal couleur est écrêté avant bornage, hors alpha).

Sortie (`brightness_equalization_types.h`) :

```cpp
struct EqualizationResult {
    std::vector<double> gainsA, gainsB;   // gain de chaque tuile, méthode A et méthode B
    double fieldStrength;                  // champ B : V(x, y) = exp(c · r²), c = fieldStrength
    std::vector<int> isolatedTiles;        // tuiles sans paire exploitable : gain 1, non égalisées
    std::vector<std::vector<int>> disconnectedComponents; // groupes sans niveau relatif mesurable
    std::vector<int> emptyPairs;           // paires sans échantillon (pas de recouvrement exploitable)
    std::size_t sampleCount;
    QualityReport before, afterA, afterB;  // qualité dans les recouvrements, en %

    double getGain(int tileIndex, CorrectionMethod method) const;
    double getFieldStrength(CorrectionMethod method) const;
};
```

---

## 3. Paramètres

| Champ | Défaut | Rôle |
|---|---|---|
| `reductionFactor` | 8 | Réduction de la tuile pour l'estimation (1/8). Le modèle n'a que n + 1 paramètres : quelques dizaines de milliers de pixels suffisent. |
| `blurSigma` | 1,5 | Sigma (px de l'image réduite) du flou gaussien appliqué avant l'estimation. |
| `borderMargin` | 40 | Pixels (pleine résolution) ignorés au bord de chaque tuile. |
| `lowThreshold`, `highThreshold` | 0,03 ; 0,97 | Pixels trop sombres ou saturés (reflets) exclus, en fraction de la dynamique. |
| `effectiveBitDepth` | 16 | Profondeur utile des pixels stockés en 16 bits (12, 14 ou 16). |
| `iterationCount` | 6 | Itérations des moindres carrés repondérés (IRLS). |
| `huberThreshold` | 1,5 | Seuil des poids de Huber, en écarts-types robustes (MAD × 1,4826). |
| `gaugeWeight` | 1000 | Poids de la contrainte « moyenne des log g = 0 ». |
| `maxSamplesPerPair` | 10 000 | Plafond d'échantillons par paire via échantillonnage par réservoir déterministe (`0` = tous les échantillons). |

Une valeur hors domaine lève `std::invalid_argument` à la construction. Les valeurs par défaut sont celles du notebook.

---

## 4. Méthode

### 4.1 Modèle

La luminosité observée d'un point du tableau dans la tuile i vaut `I_i(x, y) = g_i · V(x, y) · R`, avec `R` la réflectance (inconnue), `g_i` le gain de la tuile et `V(x, y) = exp(c · r²)` le champ d'éclairage, avec `r² = u² + v²` et `u, v ∈ [−1, 1]` les coordonnées normalisées dans la tuile. Un même point vu par deux tuiles voisines donne, en logarithme, une équation **linéaire** où `R` disparaît :

```
log I_A − log I_B = (log g_A − log g_B) + c · (r²_A − r²_B)
```

Méthode A : même équation sans le terme `c`.

### 4.2 Étapes

1. **Préparation** (`PreparationClass::reduceTile`) : la tuile est réduite au 1/8 (`INTER_AREA`) **avant** d'être convertie en luminance (RGB → gris pondéré par `COLOR_RGB2GRAY`, ramenée dans [0, 1] selon `effectiveBitDepth`), puis floutée (σ = 1,5) en ne propageant que les pixels valides (`validMask` calculé à partir des seuils avant réduction pour exclure les zones contaminées par un reflet ou trop sombres). Une tuile 8 bits passe d'abord en 16 bits pour que la moyenne ne soit pas arrondie au 1/255. La surcharge à `RegionReader` réduit par bandes sans charger la tuile pleine résolution en mémoire.
2. **Échantillons** (`AlgorithmClass::collectSamples`) : pour chaque pixel réduit de A dont `validMask != 0`, le point correspondant dans B (B placée à la translation de la paire) est lu par interpolation bilinéaire (les quatre voisins doivent avoir `validMask != 0`). Il est gardé s'il est dans les deux tuiles hors de la marge, et ni trop sombre ni saturé dans les deux, dans la limite de `maxSamplesPerPair` (échantillonnage par réservoir). On note `r²_A`, `r²_B` et `d = log I_A − log I_B`.
3. **Moindres carrés robustes** (`AlgorithmClass::solveGains`) : toutes les tuiles à la fois, contrainte de jauge **par composante connexe** (moyenne des log g nulle dans chaque groupe relié, ce qui conserve la luminosité sans inventer de lien entre composantes disjointes), puis 6 itérations IRLS avec des poids de Huber. Les **équations normales** (taille (n + 1)²) sont accumulées directement, au lieu du système complet (plusieurs millions de lignes) : chaque échantillon n'a que 2 ou 3 coefficients non nuls. Résolution par décomposition de Cholesky (`DECOMP_CHOLESKY`), avec repli sur SVD (`DECOMP_SVD`) si besoin.
4. **Bilan** (`AlgorithmClass::computeResiduals`, `AlgorithmClass::measureOverlaps`) : avant, après A et après B (voir §5).
5. **Correction** (`OutputClass::correctTile`) : `tuile / (g · exp(c · r²))`, ligne par ligne et en parallèle.

### 4.3 Différences avec le notebook

| Point | Notebook | C++ |
|---|---|---|
| Recalage des paires | SIFT (version égalisation seule) ou corrélation de phase (pipeline complet) | translations fournies par l'appelant (stitching), aucun recalage refait |
| Système | `lstsq` sur toutes les équations | équations normales accumulées, Cholesky puis repli SVD : même solution, mémoire constante |
| Échelle de réduction | 1/8 nominal | échelle réelle de chaque tuile (taille pleine / taille réduite), un peu plus précise |
| Tuile sans paire | gain issu de la solution de norme minimale | `log g = 0` imposé : gain exactement 1, signalée dans `isolatedTiles` |
| Ordre réduction / luminance | luminance puis réduction | réduction puis luminance (identique au calcul près, sans copie flottante pleine résolution) |

---

## 5. Bilan de qualité

Mesuré sur les luminances réduites, en % (plus petit = mieux) :

- **`meanDifference`** : différence absolue moyenne entre les deux tuiles dans les recouvrements, en % de la dynamique ;
- **`lowFrequencyVariation`** : le rapport de luminosité est lissé sur une grande échelle (noyau 51 px, σ = 12), puis on mesure l'écart entre ses 5e et 95e centiles ; c'est ce qui se verrait en une marche sur la couture ;
- **`residualRms`**, **`medianResidual`** : écart de luminosité restant entre pixels correspondants, sur les échantillons.

`OutputClass::buildReport(result)` écrit les gains, le champ et ces quatre mesures avant / A / B.

---

## 6. Vérification

`tests/brightness_equalization/test_brightness_equalization.cpp` (GoogleTest, lancé par `ctest`) découpe 6 tuiles (grille 2 × 3, recouvrement de 17 %, décalages perpendiculaires aléatoires, une tuile plus haute de 50 px) dans une texture générée, applique des gains et un champ connus (c = −0,12), en 8 et 16 bits mélangés, en gris puis en couleur. Il vérifie :

- les gains B à 1 % de la vérité, les gains A à 3 %, et c à 0,005 près ;
- l'écart moyen dans les recouvrements : avant > A > B, et B < 0,5 % ;
- la tuile corrigée : 16 bits, même taille et mêmes canaux, même luminosité que sa voisine dans le recouvrement, teinte conservée en couleur ;
- les cas limites : paramètre invalide, une seule tuile, indice hors limites, aucun recouvrement, tuile sans paire (gain 1), paire sans recouvrement ignorée, réduction depuis un niveau 1/8, réduction par bandes (`RegionReader`), échantillonnage par réservoir (`maxSamplesPerPair`), et correction régionale + comptage d'écrêtage (`test_region_correction.cpp`).

Résultat : gains B à 0,01 % de la vérité, c = −0,1200 (vrai −0,1200), écart moyen dans les recouvrements 8,10 % → 1,42 % (A) → 0,12 % (B) en gris.

### Comparaison avec le notebook sur le dataset 05

Mêmes 6 tuiles réelles (archive « modifié », 8 bits BGRA et 16 bits gris mélangés) et mêmes translations que le notebook `Projet_KIK_IRPA_stitching_egalisation_seamline.ipynb` (positions retenues par la corrélation de phase) :

| Mesure | Notebook Python | C++ |
|---|---|---|
| Échantillons (`maxSamplesPerPair = 0`) | 444 723 | 444 723 |
| Champ c | −0,1153 | −0,1153 |
| Écart moyen avant / A / B (%) | 11,08 / 1,58 / 1,21 | 11,08 / 1,58 / 1,21 |
| Variation BF avant / A / B (%) | 13,59 / 14,06 / 8,73 | 13,60 / 14,07 / 8,74 |
| RMS du résidu avant / A / B (%) | 42,37 / 9,81 / 9,02 | 42,36 / 9,80 / 9,01 |
| Résidu médian avant / A / B (%) | 27,36 / 3,37 / 1,76 | 27,36 / 3,37 / 1,76 |

Les écarts (0,01 au plus) viennent de l'échelle de réduction réelle et de l'ordre réduction / luminance (§4.3). Durée : 7,6 s pour lire les 6 tuiles, estimer et faire le bilan (sans écrire les tuiles corrigées).
