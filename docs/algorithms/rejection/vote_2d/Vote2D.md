# Vote 2D (`VoteRejectorClass`)

```
include/backend/algorithms/rejection/
├── outlier_rejector.h              Interface de base OutlierRejectorClass
└── vote_2d/
    └── vote_rejector.h             Déclaration de VoteRejectorClass
src/backend/algorithms/rejection/
└── vote_2d/
    └── vote_rejector.cpp           Implémentation de l'algorithme
```

---

## 1. Principe général

Soit un ensemble de $N$ paires de points homologues $(\mathbf{p}_{A,i}, \mathbf{p}_{B,i})$ détectées entre deux images $A$ et $B$, avec un score de confiance $s_i \in [0, 1]$ par paire (fourni par le matcher, 1 s'il n'y en a pas), contenant à la fois des correspondances exactes (*inliers*) et de fausses correspondances (*outliers*).

L'algorithme **Vote 2D** estime la **translation 2D** $(t_x, t_y)$ entre $B$ et $A$ et identifie les *inliers* en temps linéaire $\mathcal{O}(N)$ :

1. **Vote de Hough 2D sur grille, pondéré** : chaque paire vote, avec le poids $s_i$, pour son déplacement $\Delta_i = \mathbf{p}_{A,i} - \mathbf{p}_{B,i}$ dans une grille 2D discrète (avec un voisinage $3 \times 3$ autour de sa cellule). Le pic de votes fournit une estimation initiale $(t_x^{(0)}, t_y^{(0)})$ insensible aux *outliers* dispersés.
2. **Raffinement par médiane itérative** : 3 passes de médiane sur les déplacements situés à une distance euclidienne $\le \text{seuil}$ affinent la translation au sous-pixel.
3. **Test du second pic** : le vote est refait sans les déplacements proches de la translation retenue. Un second pic trop fort signale un **motif répété** (carrelage, trame, cadre) : la paire est rejetée plutôt que recalée d'une période sans avertissement.
4. **Masque des inliers et confiance** : les déplacements à $\le \text{seuil}$ de la translation sont les *inliers* ; la paire reçoit une confiance, que `absolute-pos` utilise dans son poids.

Le seuil est le même pour tous les matchers : SIFT pyramidal et LightGlue affinent leurs points en pleine résolution (#355) avant d'arriver ici.

---

## 2. Déroulement de l'algorithme

### Étape 1 — Coordonnées finies, poids et déplacements (`extractFiniteDeltas`)

L'algorithme vérifie d'abord que `matches.pointsInA` et `matches.pointsInB` ont la même taille $N$. Si `matches.confidenceScores` n'est pas vide et n'a pas cette taille, aucune paire n'est retenue.
Pour chaque indice $i \in \{0, \dots, N-1\}$ :
- si l'une des coordonnées $(x_{A,i}, y_{A,i}, x_{B,i}, y_{B,i})$ est `NaN` ou infinie, la paire est ignorée ;
- si son poids $w_i$ ($s_i$, ou 1 sans scores) n'est pas fini ou est $\le 0$, la paire est ignorée : un point de score nul ne vote pas et ne peut pas être *inlier* ;
- sinon, le déplacement est calculé en double précision, et $w_i$ et l'indice d'origine $i$ (`validIndices`) sont conservés :

$$\Delta x_i = x_{A,i} - x_{B,i}, \quad \Delta y_i = y_{A,i} - y_{B,i}$$

Si le nombre de déplacements valides est strictement inférieur à `minMatches`, l'algorithme s'arrête et renvoie `false`.

---

### Étape 2 — Vote 2D pondéré avec voisinage $3 \times 3$ (`accumulateNeighborhoodVotes`)

L'espace des déplacements est découpé en cellules carrées de côté $c = \text{case}$ (en pixels). Les indices de la cellule centrale de $\Delta_i$ sont :

$$c_{x,i} = \left\lfloor \frac{\Delta x_i}{c} \right\rfloor, \quad c_{y,i} = \left\lfloor \frac{\Delta y_i}{c} \right\rfloor$$

Pour qu'un groupe de vrais déplacements à cheval sur deux cases ne voie pas ses votes partagés, chaque correspondance vote dans sa cellule et ses **8 voisines** (rayon `NEIGHBORHOOD_WINDOW_RADIUS = 1`). Chaque cellule cumule le poids des votes et leur nombre :

$$\forall (\delta_y, \delta_x) \in \{-1, 0, 1\}^2, \quad \text{poids}[(c_{y,i} + \delta_y, c_{x,i} + \delta_x)] \mathrel{+}= w_i, \quad \text{nombre}[\dots] \mathrel{+}= 1$$

Les votes sont stockés dans une table creuse `std::map<std::pair<int, int>, VoteCell>` indexée par `(cellY, cellX)`. Un déplacement dont l'indice de cellule dépasse $10^8$ en valeur absolue (`MAX_GRID_COORDINATE`) est ignoré, pour ne pas déborder l'entier.

---

### Étape 3 — Extraction du pic (`findPrimaryPeakCell`, `extractVotePeak`)

`findPrimaryPeakCell` retient la cellule de **plus fort poids parmi celles qui ont au moins `minInliers` votants**. Si aucune ne les a, elle prend la plus forte de toutes (la paire sera de toute façon rejetée à l'étape 6). Ainsi, un ou deux aberrants de très fort score ne l'emportent pas sur un vrai groupe de points de score moyen.

Plusieurs cellules proches peuvent avoir le même poids (plateau du lissage $3 \times 3$). `extractVotePeak` prend le **barycentre** des cellules à égalité (à `VOTE_TIE_TOLERANCE = 1e-9` près) situées à au plus 2 cellules de la première, au lieu de la première rencontrée dans l'ordre de la table. L'estimation initiale est le centre de ce barycentre (`GRID_CELL_CENTER_OFFSET = 0.5`) :

$$t_x^{(0)} = (\bar{c}_x + 0{,}5) \cdot c, \quad t_y^{(0)} = (\bar{c}_y + 0{,}5) \cdot c$$

---

### Étape 4 — Raffinement par médiane itérative (`refineTranslation`, `computeMedian`)

Le pic a une résolution limitée au pas de grille $c$. L'algorithme effectue **3 passes** (`MEDIAN_REFINEMENT_ITERATIONS = 3`). À chaque itération $k$ :

1. **Inliers courants (`collectInliersForCenter`)** : déplacements valides dans le disque de rayon $R = \text{seuil}$ centré en $(t_x^{(k)}, t_y^{(k)})$ :
   $$\mathcal{I}^{(k)} = \left\{ i \;\middle|\; \sqrt{(\Delta x_i - t_x^{(k)})^2 + (\Delta y_i - t_y^{(k)})^2} \le R \right\}$$
2. Si $\mathcal{I}^{(k)}$ est vide, la boucle s'interrompt.
3. **Médiane par axe (`computeMedian`)**, non pondérée :
   $$t_x^{(k+1)} = \operatorname{médiane}_{i \in \mathcal{I}^{(k)}}(\Delta x_i), \quad t_y^{(k+1)} = \operatorname{médiane}_{i \in \mathcal{I}^{(k)}}(\Delta y_i)$$

La médiane d'un vecteur de taille $M$ est calculée en $\mathcal{O}(M)$ via `std::nth_element` ; si $M$ est pair, c'est la demi-somme des deux valeurs centrales.

---

### Étape 5 — Test du second pic (`computeSecondPeakRatio`)

Autour de la translation raffinée $(t_x, t_y)$, les déplacements à moins de $2R$ (`PEAK_EXCLUSION_THRESHOLD_MULTIPLIER = 2`) forment le premier pic : leur poids total est $V_1$. Les autres revotent sur la même grille (étape 2), et `findPrimaryPeakCell` donne le second pic, de poids $V_2$.

- Si le second pic a moins de `minInliers` votants, ou si $V_1 = 0$, le rapport vaut 0 : un aberrant isolé ne fait pas un motif répété.
- Sinon, $\rho = V_2 / V_1$. Si `maxSecondPeakRatio` $< 1$ et $\rho >$ `maxSecondPeakRatio`, `estimate()` renvoie `false` avec la raison `ambiguous second peak (repetitive pattern)` (`getFailureReason()`).

L'exclusion se fait par distance euclidienne à la translation raffinée, et non par cellules autour du pic de l'étape 3 : deux modes à 4 px l'un de l'autre, ou en diagonale dans la même cellule lissée, restent deux pics distincts. $V_1$ est un poids de points (disque de rayon $2R$) et $V_2$ un poids de cellule lissée (fenêtre $3c \times 3c$) : avec les valeurs par défaut, les deux supports sont du même ordre (environ 28 px² contre 9 px²), et le test est un peu plus tolérant qu'un rapport de 0,5 exact.

---

### Étape 6 — Inliers, confiance et résultat (`markInliers`, `computePairConfidence`, `filterMatches`)

Le masque `out.inlierMask` (taille $N$) vaut 1 pour les déplacements valides à $\le R$ de $(t_x, t_y)$. Si leur nombre $n$ est strictement inférieur à `minInliers`, le masque est remis à 0 et `estimate()` renvoie `false` (raison `insufficient valid correspondences or inliers`).

Sinon :
- `out.transformBToA` reçoit la translation pure $\begin{pmatrix} 1 & 0 & t_x \\ 0 & 1 & t_y \\ 0 & 0 & 1 \end{pmatrix}$ (`CV_64F`) ;
- `out.confidence` reçoit la **confiance de la paire** (#325) :
  $$\text{confiance} = \frac{n}{N_\text{valides}} \times (1 - \rho)$$
  Le nombre de points et leurs scores n'y entrent pas : `absolute-pos` les compte déjà dans le poids de la paire ;
- `filterMatches` ne garde dans `matches` que les points du masque (et leurs scores), et copie $(t_x, t_y)$ dans `(translationX, translationY)` ; `filterPairMatches` copie en plus la confiance dans `PairMatches::confidence`.

---

## 3. Paramètres

Les paramètres sont passés en JSON au constructeur `VoteRejectorClass(const Json& parameters)`. Toute clé absente prend sa valeur par défaut :

| Clé JSON | Type | Défaut | Bornes | Description |
|---|---|---|---|---|
| `"seuil"` (ou `"ransacReprojThreshold"`) | `double` | `1.5` | $\ge 10^{-6}$ | Rayon $R$ (px) autour de $(t_x, t_y)$ pour accepter un déplacement comme *inlier* ; le premier pic est exclu sur $2R$ au test du second pic. |
| `"case"` | `double` | `1.0` | $\ge 10^{-6}$ | Côté $c$ (px) d'une cellule de la grille de vote. |
| `"minMatches"` | `int` | `3` | $\ge 2$ | Nombre minimal de déplacements valides avant le vote. |
| `"minInliers"` | `int` | `3` | $\ge 2$ | Nombre minimal d'*inliers* pour valider la translation, et de votants pour qu'une cellule compte comme pic. |
| `"maxSecondPeakRatio"` | `double` | `0.5` | $[0, 1]$ | Rejet si $V_2 / V_1$ dépasse ce rapport ; 1 désactive le test. |

La comparaison à `overlap-estimation` (`overlapMargin`) est faite par le step, qui a accès au DataStore : voir [Vote2DStep.md](../../../steps/Vote2DStep.md).

---

## 4. Interface C++

```cpp
namespace Vote2DNs {

class VoteRejectorClass : public RejectionNs::OutlierRejectorClass {
public:
    VoteRejectorClass() = default;
    explicit VoteRejectorClass(const Json& parameters);

    // Calcule out.transformBToA (3x3 CV_64F), out.inlierMask et out.confidence sans modifier matches.
    bool estimate(const DataNs::Matches& matches, DataNs::Alignment& out) override;

    // Appelle estimate(), conserve uniquement les inliers dans matches et met à jour (translationX, translationY).
    bool filterMatches(DataNs::Matches& matches, DataNs::Alignment& out);

    // Appelle filterMatches() sur pairMatches.featureMatches et copie out.confidence dans pairMatches.confidence.
    bool filterPairMatches(DataNs::PairMatches& pairMatches, DataNs::Alignment& out);

    // Raison du dernier échec de estimate() (vide après un succès).
    const std::string& getFailureReason() const;
};

using VoteRejector = VoteRejectorClass;

} // namespace Vote2DNs

namespace RejectionNs {
using VoteRejectorClass = Vote2DNs::VoteRejectorClass;
using VoteRejector = Vote2DNs::VoteRejector;
} // namespace RejectionNs
```

---

## 5. Emplacements du code implémenté (Algorithme et Step)

### 5.1 Algorithme Vote 2D (`algorithms/rejection/vote_2d/`)

| Fichier | Rôle général |
|---|---|
| [`include/backend/algorithms/rejection/outlier_rejector.h`](../../../../include/backend/algorithms/rejection/outlier_rejector.h) | Définit l'interface abstraite `RejectionNs::OutlierRejectorClass` (`estimate(matches, out)`) commune aux méthodes de rejet des aberrants. |
| [`include/backend/algorithms/rejection/vote_2d/vote_rejector.h`](../../../../include/backend/algorithms/rejection/vote_2d/vote_rejector.h) | Déclare la classe `VoteRejectorClass` (dans `Vote2DNs` et exposée sous `RejectionNs::VoteRejectorClass`), ses constructeurs et ses méthodes publiques. |
| [`src/backend/algorithms/rejection/vote_2d/vote_rejector.cpp`](../../../../src/backend/algorithms/rejection/vote_2d/vote_rejector.cpp) | Contient toute l'implémentation du calcul de Vote 2D et du filtrage des correspondances. |

#### Fonctions de `vote_rejector.cpp`, dans l'ordre du fichier

- **`extractFiniteDeltas(matches)`** : étape 1, déplacements et poids des paires valides.
- **`accumulateNeighborhoodVotes(centerCell, weight, votes)`** : ajoute un vote pondéré dans les 9 cellules du voisinage $3 \times 3$.
- **`findPrimaryPeakCell(votes, minInliers)`** : cellule de plus fort poids parmi celles qui ont au moins `minInliers` votants (repli sur toutes).
- **`computeSecondPeakRatio(deltas, translation, voteParams)`** : étape 5, rapport $V_2 / V_1$.
- **`extractVotePeak(votes, voteParams)`** et **`computeVoteMode(deltas, voteParams)`** : étapes 2 et 3, vote puis barycentre du plateau du pic.
- **`readVoteParameters(params)`** : lit et borne les paramètres.
- **`computePairConfidence(inlierCount, deltas, secondPeakRatio)`** : confiance de l'étape 6.
- **`computeMedian`**, **`collectInliersForCenter`**, **`refineTranslation`** : étape 4.
- **`markInliers`** et **`retainInlierPoints`** : masque des inliers et filtrage des points.
- **`VoteRejectorClass::estimate`**, **`filterMatches`**, **`filterPairMatches`** : interface publique.

---

### 5.2 Step du pipeline (`steps/vote_2d_step.*`)

| Fichier | Rôle général |
|---|---|
| [`include/backend/steps/vote_2d_step.h`](../../../../include/backend/steps/vote_2d_step.h) | Déclare `StepsNs::Vote2DInput` (`seuil = 0.f` auto, `cellSize = 0.f` auto, plancher `1.5f` / `1.0f`, ratio `0.0008`, `minMatches = 3`, `minInliers = 3`, `maxSecondPeakRatio = 0.5f`, `overlapMargin = 20.0f`), `StepsNs::Vote2DOutput` (clé `"matches"`, type `"PairMatches"`) et `StepsNs::Vote2DStepClass`. |
| [`src/backend/steps/vote_2d_step.cpp`](../../../../src/backend/steps/vote_2d_step.cpp) | Step `"vote-2d"` : lit `"matches"` (et `"tiles"` / `"overlapEstimates"` si présents), résout `seuil` et `case` par paire en mode auto (`0`), applique `VoteRejectorClass`, retire les paires qui s'écartent de `overlap-estimation` et publie les paires gardées dans `"matches"`, même vides. |
| [`src/backend/core/pipeline/pipeline_builder.cpp`](../../../../src/backend/core/pipeline/pipeline_builder.cpp) | Enregistre la clé `"vote-2d"` dans `stepRegistry()`. |
| [`tests/steps/test_vote_2d_step.cpp`](../../../../tests/steps/test_vote_2d_step.cpp) | Tests GoogleTest du rejector et du step : voir la liste dans [Vote2DStep.md](../../../steps/Vote2DStep.md#tests). |

#### Fonctions de `vote_2d_step.cpp`

- **`Vote2DStepClass::Vote2DStepClass(input)`** : configuration par défaut (nom `"vote-2d"`, 6 paramètres, entrée et sortie `"matches"`).
- **`Vote2DStepClass::readInput()`** : lit les paramètres et lève `std::invalid_argument` hors bornes (`seuil` et `case` ≥ 0, `minMatches` et `minInliers` ≥ 2, `maxSecondPeakRatio` dans ]0, 1], `overlapMargin` ≥ 0).
- **`resolvePairThresholds(pair, input, tileMaxDims)`** : calcule pour chaque paire le seuil effectif (`max(1.5, round(0.0008 * maxDim))` si `seuil == 0`, fallback `1.5` sans `tiles`) et la taille de cellule (`max(1.0, round(effectiveSeuil / 1.5))` si `case == 0`).
- **`agreesWithOverlapEstimate(pair, context)`** : vrai si la translation reste à moins de `overlapMargin` px de celle de `overlap-estimation`, ou s'il n'y a rien à comparer.
- **`filterPairs(pairs, context, keptPairs, failures)`** : applique le rejector puis la comparaison à chaque paire ; les paires rejetées vont dans `failures` avec leur raison.
- **`Vote2DStepClass::execute()`** : lit les entrées, filtre, remplit `result` (`pairs`, `kept`, `removed`, `failures`, `error`) et publie `"matches"`, même si aucune paire n'est gardée (pour que `manual-matches` puisse prendre le relais).
