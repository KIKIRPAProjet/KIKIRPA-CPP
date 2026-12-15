# Vote2DStepClass

Code : `steps/vote_2d_step.h` / `.cpp` (namespace `StepsNs`). Algorithme : `algorithms/rejection/vote_2d/vote_rejector` ([Vote2D.md](../algorithms/rejection/vote_2d/Vote2D.md)).

Step de rejet des correspondances aberrantes (*outliers*), enregistré sous `vote-2d`. Placé après un step d'appariement (`phase-correlation`, `sift` ou `lightglue`), il filtre chaque paire de `matches` par vote de Hough 2D et médiane itérative (`RejectionNs::VoteRejectorClass`), ne garde que les correspondances cohérentes (*inliers*), recalcule la translation `(translationX, translationY)` et retire les paires qui n'ont pas assez d'inliers, celles dont le vote a un second pic trop fort (motif répété) et celles qui s'écartent trop de `overlap-estimation`. Il pose une confiance par paire, que `absolute-pos` utilise dans le poids. Il ne relit aucune image.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `phase-correlation`, `sift` ou `lightglue` |
| Entrée facultative | `tiles` | `Tiles` | `DataNs::TileList` | `import` (lue si présente pour adapter `seuil` et `case` en mode automatique) |
| Entrée facultative | `overlapEstimates` | `OverlapEstimates` | `DataNs::OverlapEstimates` | `overlap-estimation` (lue si présente, pas déclarée en entrée) |
| Sortie | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `manual-matches`, `absolute-pos`, `intensity-correction` |

- **Lit** dans chaque entrée de `matches` les identifiants `tileIdA`, `tileIdB`, la direction `direction` et les correspondances `featureMatches` (`pointsInA`, `pointsInB`, `confidenceScores`). Si `tiles` est présent dans le DataStore, lit les dimensions de pleine résolution (niveau 0) des deux tuiles de chaque paire pour dimensionner les seuils automatiques. Aucune image n'est relue.
- **Écrit** dans `matches` (en remplaçant l'entrée) uniquement les paires validées par le vote 2D : `pointsInA`, `pointsInB` et `confidenceScores` sont réduits aux seuls *inliers*, et `(translationX, translationY)` est mise à jour avec la translation 2D raffinée par médiane itérative (en pixels de pleine résolution, dans le repère de la tuile A). `confidence` reçoit la confiance de la paire, dans [0, 1] : part d'inliers × (1 − votes du second pic / votes du premier).
- Si **aucune paire** ne survit, la liste vide est publiée et `execute()` renvoie `true` : `manual-matches` peut encore ajouter des paires saisies à la main, et `absolute-pos` pose les tuiles sans paire à leur position nominale.

`getResult()` : `pairs` (nombre de paires conservées), `kept` (identique à `pairs`), `removed` (nombre de paires écartées), `failures` (`{idA, idB, reason}` pour chaque paire écartée) et `error` (vide en cas de succès, message d'erreur en cas d'échec).

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `seuil` | `float` | `0.0` | Rayon de tolérance euclidienne (en px) autour de la translation estimée pour qualifier un point d'inlier. `0` = automatique selon la taille des tuiles de la paire ($\ge 0$) |
| `case` | `float` | `0.0` | Taille des cellules (en px) de la grille d'accumulation 2D dans l'espace des déplacements $(\Delta x, \Delta y)$. `0` = automatique, proportionnelle au seuil effectif ($\ge 0$) |
| `minMatches` | `int` | `3` | Nombre minimal de correspondances à coordonnées finies requis pour tenter l'estimation d'une paire ($\ge 2$) |
| `minInliers` | `int` | `3` | Nombre minimal d'inliers requis pour valider et conserver une paire ($\ge 2$) |
| `maxSecondPeakRatio` | `float` | `0.5` | Rejet de la paire si votes du second pic / votes du premier dépasse ce rapport (motif répété). Dans ]0, 1] ; 1 désactive le test |
| `overlapMargin` | `float` | `20.0` | Écart maximal (px) entre la translation retenue et celle de `overlap-estimation` ; au-delà, la paire est retirée. 0 désactive la comparaison ($\ge 0$) |

Le seuil ne dépend pas du matcher : SIFT et LightGlue affinent leurs points en pleine résolution (#355) avant le vote. Un point que l'affinage n'a pas pu corriger garde son erreur d'image réduite et sort en général comme aberrant.

En mode automatique (`seuil = 0`), pour chaque paire dont les tuiles figurent dans `tiles`, soit `maxDim` la plus grande dimension (largeur ou hauteur, niveau 0) des deux tuiles :
- `effectiveSeuil = max(1.5, round(0.0008 * maxDim))` (reste à `1,5 px` jusqu'à ~1874 px, donne `4 px` pour 5000 px, `9 px` pour 11 600 px avec un rayon d'exclusion de `18 px` cohérent avec `overlapMargin = 20 px`) ; si `tiles` est absent, repli sur `1.5 px`.
- En mode automatique (`case = 0`), `effectiveCase = max(1.0, round(effectiveSeuil / 1.5))` (ou `1.0 px` si `effectiveSeuil <= 1.5`), afin de garder la grille $3 \times 3$ cohérente avec l'échelle du seuil.
- Toute valeur explicite `> 0` passée dans le script reste conservée telle quelle.

Dans la structure C++ `StepsNs::Vote2DInput`, le paramètre JSON `"case"` (mot-clé réservé en C++) correspond au champ `cellSize`.

## Fonctionnement

Pour chaque paire de tuiles présente dans `matches`, le step appelle `RejectionNs::VoteRejectorClass::filterPairMatches` (détaillé dans [Vote2D.md](../algorithms/rejection/vote_2d/Vote2D.md)) :

1. Filtrage des coordonnées non finies (`NaN`, `Inf`) et des points de score nul, rejet si `confidenceScores` non vide a une taille différente de `pointsInA`, puis calcul des déplacements $\Delta_i = \mathbf{p}_{A,i} - \mathbf{p}_{B,i}$. Si moins de `minMatches` déplacements sont valides, la paire est rejetée.
2. Discrétisation des déplacements sur une grille de pas `case` et vote de chaque correspondance, pondéré par son score, dans un voisinage $3 \times 3$ autour de sa cellule.
3. Extraction déterministe du mode de vote : cellule de plus fort poids parmi celles qui ont au moins `minInliers` votants, barycentre des cellules à égalité proches.
4. Raffinement sous-pixel de la translation $(t_x, t_y)$ par 3 passes de médiane $L_1$ sur les correspondances situées à une distance euclidienne $\le \text{seuil}$.
5. Sélection finale des *inliers* à distance $\le \text{seuil}$ de la translation raffinée : si leur nombre est supérieur ou égal à `minInliers`, seuls ces points et leurs scores sont conservés dans `featureMatches`, et `(translationX, translationY)` reçoit $(t_x, t_y)$. Sinon, la paire est écartée et ajoutée à `result["failures"]`.

Entre les étapes 4 et 5, les correspondances à moins de 2 × `seuil` de la translation sont exclues et le vote est refait sur les autres : si ce second pic a au moins `minInliers` votants et que son poids dépasse `maxSecondPeakRatio` × le poids du premier, la paire est rejetée (`ambiguous second peak (repetitive pattern)`).

Après l'étape 5, si `overlapEstimates` contient la paire et que `overlapMargin > 0`, une translation à plus de `overlapMargin` px de celle de `overlap-estimation` retire la paire (`translation diverges from overlap-estimation`) : c'est le cas d'un recalage d'une période sur un motif répété que le second pic n'a pas vu.

## Exemple JSON

```json
{
  "pipeline": {
    "steps": [
      { "name": "import", "parameters": [ { "valueType": "string", "name": "path", "value": "images/" } ] },
      { "name": "sift" },
      { "name": "vote-2d",
        "parameters": [
          { "valueType": "float", "name": "seuil", "value": 0.0 },
          { "valueType": "float", "name": "case", "value": 0.0 },
          { "valueType": "int", "name": "minMatches", "value": 3 },
          { "valueType": "int", "name": "minInliers", "value": 3 },
          { "valueType": "float", "name": "maxSecondPeakRatio", "value": 0.5 },
          { "valueType": "float", "name": "overlapMargin", "value": 20.0 }
        ] },
      { "name": "absolute-pos" }
    ]
  }
}
```

## Erreurs

`execute()` renvoie `false`, place la cause dans `result["error"]` et **ne modifie pas** l'entrée `matches` présente dans le DataStore si :

- aucun `DataStoreClass` n'est attaché au step ;
- la clé `matches` est absente du DataStore ou d'un autre type ;
- `seuil` ou `case` n'est pas fini ou est $< 0$ ;
- `minMatches` ou `minInliers` est $< 2$ ou hors de la plage `int` ;
- `maxSecondPeakRatio` n'est pas dans ]0, 1] ou `overlapMargin` est négatif ou non fini.

Une paire rejetée n'est pas une erreur : elle va dans `result["failures"]` avec son motif (`insufficient valid correspondences or inliers`, `ambiguous second peak (repetitive pattern)` ou `translation diverges from overlap-estimation`), que l'interface traduit en phrase.

## Tests

Fichier : `tests/steps/test_vote_2d_step.cpp` (cible `test_vote_2d_step`, label `unit`).

Couvre :
- le filtrage nominal des *outliers*, la mise à jour de `(translationX, translationY)` et le rejet d'une paire insuffisante dans `failures` ;
- la publication d'une liste vide quand aucune paire ne survit, et le rattrapage d'une paire ambiguë par `manual-matches` puis `absolute-pos` sur deux tuiles ;
- le rejet d'un motif périodique à deux pics égaux, de pics distincts à 4 px et en diagonale, et la désactivation par `maxSecondPeakRatio = 1` ;
- la pondération par les scores (score nul ignoré, aberrant isolé de fort score sans faux second pic) ;
- un bruit sous le pixel (point affiné) gardé et un bruit de ±2 px rejeté au seuil par défaut ;
- le rejet d'une translation à une période de `overlap-estimation`, la tolérance de 3 px et la désactivation par `overlapMargin = 0` ;
- la confiance de paire et sa restauration par checkpoint ;
- l'adaptation automatique de `seuil` / `case` sur petites (`1000×800`, plancher `1,5` / `1,0`) et grandes tuiles (`11600×8700`, `9` / `6` px), ainsi que le respect d'un `seuil` explicite `> 0` ;
- la lecture des paramètres `seuil`, `case`, `minMatches` et `minInliers` depuis un script JSON (`importConfig`) ;
- le rejet des paramètres hors bornes et des entrées manquantes ;
- le filtrage des coordonnées non finies (`NaN`, `Inf`) et le rejet des paires dont `confidenceScores` a une taille incohérente avec `pointsInA` ;
- la vérification de l'enchaînement par `PipelineNs::buildPipeline` (refusé sans step d'appariement en amont, accepté entre `phase-correlation` et `absolute-pos`) ;
- la sauvegarde et la restauration de la sortie filtrée via `CheckpointNs::CheckpointClass`.
