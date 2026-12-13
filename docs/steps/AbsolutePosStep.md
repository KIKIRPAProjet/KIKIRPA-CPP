# AbsolutePosStep

`StepsNs::AbsolutePosStepClass`, enregistré sous `absolute-pos`, convertit les translations relatives des appariements en positions absolues dans le repère d'une tuile de référence. Il ne charge aucune image et ne relance ni le matcher ni le rejet des aberrants.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Entrée | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `phase-correlation`, `sift`, `lightglue`, `vote-2d` ou `manual-matches` |
| Sortie | `positions` | `Positions` | `std::vector<DataNs::TilePositionData>` | `intensity-correction`, `graphcut`, `dynamic-programming-dijkstra`, `fusion` |
| Sortie | `pairResiduals` | `PairResiduals` | `std::vector<DataNs::PairResidual>` | pas encore de consommateur |

- **Lit** dans `tiles` l'identifiant de chaque tuile (`TileClass::getId()`), et, pour placer les tuiles isolées, sa case (`getGridRow()`, `getGridColumn()`) et la taille de la tuile de référence. Ni le nom du fichier ni l'image ne sont lus.
- **Lit** dans `matches` `tileIdA`, `tileIdB`, `translationX` et `translationY`, et, pour le poids de la paire, son origine (`source`), sa confiance (`confidence`, posée par `vote-2d`), le **nombre** de ses points et leurs **scores** (`confidenceScores`) (voir [Poids](#poids-dune-paire)). Les coordonnées des points ne servent pas.
- **Écrit** dans `positions` une entrée par tuile, dans l'ordre de `tiles` : `tileId` (l'identifiant de la tuile, `TileClass::getId()`) ; `position`, le coin haut-gauche de la tuile en pixels de pleine résolution, dans le repère de la tuile de référence placée en (0, 0) (les valeurs négatives sont possibles) ; et `rotationRadians`, toujours 0.
- **Écrit** dans `pairResiduals` une entrée par paire utilisée : l'écart entre la translation mesurée et les positions ajustées (voir [Écart de chaque paire après ajustement](#écart-de-chaque-paire-après-ajustement)).

`AbsolutePosOutput` regroupe `key`, `value`, `type` pour les positions, et `residualsKey`, `residuals`, `residualsType` pour les écarts. `getOutput()` donne les positions et les écarts détaillés ; `getResult()` ne contient qu'un résumé :

| Clé | Contenu |
|---|---|
| `pairs` | nombre de paires valides passées au solveur (retirées comprises) |
| `positions` | nombre de positions publiées (toutes les tuiles) |
| `failures` | paires ignorées avant le calcul : `{idA, idB, reason}` |
| `rejectedPairs` | paires retirées par l'ajustement robuste : `{idA, idB, residual}`, `residual` = norme de l'écart final en px |
| `isolatedTiles` | identifiants des tuiles qu'aucune paire gardée ne relie à la référence, placées sur la grille nominale |
| `manualPairsInConflict` | paires saisies à la main que les autres mesures contredisent de plus de `rejectionThreshold` : `{idA, idB, residual}`. Elles sont gardées, mais à revoir |
| `error` | raison de l'échec, vide en cas de succès |

`rejectedPairs`, `isolatedTiles` et `manualPairsInConflict` disent à l'opérateur quelles paires vérifier ou saisir à la main (`manual-matches`). L'interface (`pipeline_results.cpp`, onglet Paire) les affiche « À vérifier » : une paire retirée ou une correction manuelle contredite avec son écart ; une paire qui touche une tuile isolée avec « placée à sa position nominale : aucune paire fiable ne la relie aux autres » (une paire en échec le reste, avec cette raison). Une paire de grille d'une tuile isolée qui n'apparaît nulle part est ajoutée en échec, pour que l'opérateur puisse la corriger et relier la tuile. Le type `Positions` est pris en charge par les checkpoints et consommé par `intensity-correction`, `graphcut`, `dynamic-programming-dijkstra` et `fusion`.

Les identifiants numériques de `TileClass` relient les paires aux tuiles, et identifient aussi les positions produites. Ils doivent être uniques. Le nom des fichiers n'a aucune importance : la case de chaque tuile est fixée par `import` (voir [ImportStep.md](ImportStep.md)).

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `referenceTileId` | `int` | `-1` | tuile fixée en (0, 0) ; `-1` = la tuile de plus petit identifiant |
| `overlap` | `float` | `0.2` | recouvrement nominal horizontal (fraction de la tuile, dans ]0, 1[) ; vertical aussi si `verticalOverlap` = 0 |
| `verticalOverlap` | `float` | `0` | recouvrement nominal vertical ; `0` = comme `overlap` |
| `huberIterations` | `int` | `10` | résolutions repondérées (IRLS) après la première, de 0 à 100 ; `0` = moindres carrés pondérés simples |
| `huberThreshold` | `float` | `2.5` | px : au-delà de ce résidu, le poids d'une paire décroît |
| `rejectionThreshold` | `float` | `10` | px : résidu au-delà duquel une paire fausse est cherchée et retirée |

`referenceTileId` sélectionne, à `-1`, la tuile de plus petit identifiant numérique, indépendamment de l'ordre de `tiles`. Sinon, la valeur doit désigner une tuile présente dans l'entrée. Sa position est fixée à `(0, 0)`. Les positions des autres tuiles peuvent être négatives : le step ne translate pas les résultats vers une boîte englobante positive.

`overlap` et `verticalOverlap` suivent la convention des steps d'appariement (`lightglue`, `sift`, `overlap-estimation`) ; ils ne servent qu'à placer les tuiles isolées. L'interface les remplit avec les recouvrements du projet (`createStepJson`, `project_setup_model.cpp`).

La validation des clés et des types est assurée par `StepClass::importConfig()` ; le step vérifie la présence de la référence, les bornes des recouvrements et des seuils, et la cohérence des données. Une valeur invalide fait échouer le step avec un message qui nomme le paramètre.

## Calcul

Chaque paire fournit la contrainte :

```
positionB - positionA = (translationX, translationY)
```

Les translations doivent être exprimées en pixels pleine résolution, dans les repères des tuiles complètes. Ce sont les champs `featureMatches.translationX` et `translationY` ; les points bruts ne sont pas recalculés ni filtrés ici. Les correspondances aberrantes doivent être rejetées en amont.

Le solveur commun `PositioningNs::solveRelativePositions()` (`algorithms/stitching/positioning/position_solver.h`) ajuste toutes les contraintes simultanément. Une boucle de mesures incohérentes est donc ajustée globalement, contrairement à une simple propagation suivant un chemin dans le graphe. L'ancien `TilePositioner` (code mort) utilise le même solveur, en ne lui passant que les paires du groupe de la tuile de référence, seul publié.

1. **Moindres carrés pondérés.** Chaque paire pèse son poids `w` (voir ci-dessous). Le système est résolu par ses équations normales `AᵀWA · p = AᵀW · t` (une colonne pour x, une pour y, la même matrice), par **Cholesky** (`cv::DECOMP_CHOLESKY`) : la matrice est symétrique définie positive tant que chaque tuile est reliée à une ancre. Sans aberrant, avec des poids égaux, le résultat est celui de l'ancienne SVD (vérifié à 1e-6 px près par les tests).
2. **IRLS de Huber.** Après chaque résolution, le poids d'une paire automatique devient `w × min(1, huberThreshold / résidu)`, et le système est résolu de nouveau, `huberIterations` fois au plus (arrêt dès que plus aucune position ne bouge de 1e-6 px). Une paire décalée d'une période de motif perd son influence au lieu d'être répartie sur toute la mosaïque.
3. **Retrait.** Tant qu'une paire automatique a un résidu supérieur à `rejectionThreshold`, le solveur cherche la paire qui explique le mieux l'écart (`findWorstMeasurement`) : celle dont le retrait ferait le plus baisser l'erreur totale `Σ w × résidu²`, et dont l'écart à ce que prédisent les autres paires dépasse aussi le seuil. Elle est retirée, tout est recalculé sans elle (étapes 1 et 2), et on recommence. Le résidu seul ne suffit pas à la désigner : une paire juste mais faible cède plus que la paire fausse et peut prendre le plus fort résidu. Retirer plusieurs paires d'après les mêmes résidus en retirerait de bonnes : une seule paire fausse décale aussi les paires justes qui la touchent. Une paire saisie à la main n'est jamais retirée ni dépondérée (`RelativeTilePosition::isRejectable = false`) : si son résidu dépasse le seuil, elle est listée dans `manualPairsInConflict`. Une paire n'est retirée que si **son écart la désigne** (`isIdentifiable`) : jamais si son retrait coupe sa composante en deux, ni si une autre paire rejetable ferme exactement les mêmes boucles qu'elle, c'est-à-dire si le retrait de l'une rend l'autre indispensable. C'est le cas des paires d'une boucle seule (grille 2 × 2), des deux paires d'une tuile de coin, ou de deux mesures contradictoires seules à relier une tuile. L'écart dit alors qu'une des deux est fausse, ou que les tuiles ne tiennent pas en simple translation (rotation, déformation), mais pas laquelle : les deux sont gardées et l'écart reste réparti, au lieu de tomber sur la paire la plus faible. Ce conflit ambigu est mis de côté pendant la recherche (une de ses paires est ignorée, ce qui ouvre ses boucles), puis rétabli dans la solution finale : il ne fait pas accuser une paire juste à sa place, et ne cache pas une paire fausse ailleurs dans la mosaïque. Une paire manuelle fait foi : face à elle, l'autre est désignée. Une paire seule à relier deux parties de la mosaïque a de toute façon un résidu nul. Exemple réel (Bles, grille 2 × 2) : la boucle ne se ferme pas à 23 px, parce que les décalages varient de 20 à 70 px le long des coutures ; avant cette règle, la paire la plus faible (un seul point local) était retirée et portait seule les 23 px.

Limite connue : une tuile de coin n'a que deux paires. Si l'une est fausse, rien ne dit laquelle (une mesure contre une, le reste de la mosaïque étant rigide) : aucune n'est retirée, la pondération (confiance, nombre de points, Huber) les départage, et la tuile est placée entre les deux. Corriger à la main l'une de ces deux paires tranche : l'autre, si elle la contredit, est alors désignée et retirée. Ce n'est pas vrai d'une boucle de paires automatiques que rien d'autre ne vérifie, comme une grille 2 × 2 : corriger une paire qui était déjà juste ne désigne pas la fausse, car les paires automatiques restantes ferment toujours la même boucle et sont toutes gardées. Il faut y trouver la paire fausse (en regardant chaque couture) et corriger celle-là. Huber dépondère encore la paire de plus grand résidu, même quand rien ne la désigne : sur une boucle seule, l'écart se concentre sur la paire la plus faible (19,8 px sur 23 pour Bles, contre 10 px sans Huber).

Le type `PairMatches` ne transporte pas d'angle relatif : **ce step ne calcule pas les rotations**, et `rotationRadians` vaut zéro dans `positions`. Le solveur ne résout plus de colonne de rotation (elle recevait toujours 0 ici) ; `TilePositionData::rotationRadians` est gardé pour ne rien changer en aval.

La matrice normale est stockée dense (nombre de tuiles hors ancres au carré). Sa factorisation de Cholesky coûte bien moins que la SVD de la matrice des contraintes (contraintes × tuiles) de l'ancienne version, mais elle est refaite à chaque itération de l'IRLS et à chaque tour de retrait. Pour quelques centaines de tuiles, c'est négligeable devant l'appariement ; un très grand graphe (plusieurs milliers de tuiles) demanderait un solveur creux, la matrice ne contenant que les voisines directes.

### Poids d'une paire

`assignPairWeights` (`absolute_pos_step.cpp`) fixe le poids en deux temps, car deux cas dépendent des autres paires :

- **paire automatique avec points** (`computePointWeight`) : confiance moyenne des points (scores de 0 à 1 du matcher) × √(min(1, nombre de points / 16)) × confiance de la paire (`PairMatches::confidence`), avec un plancher de 0,01. La confiance de la paire vient de `vote-2d` (#325) : part d'inliers × (1 − votes du second pic / votes du premier). Elle baisse quand beaucoup de points sont aberrants ou quand un motif répété donne un second pic, même sous le seuil de rejet. Elle vaut 1 si aucun step ne l'a calculée (corrélation de phase sans `vote-2d`, anciens checkpoints). En dessous de 16 points, une paire est moins sûre ; au-delà, son poids ne grandit plus, car les points d'une même paire ne sont pas des mesures indépendantes (un motif répété en fournit beaucoup de faux). Des scores absents ou incohérents comptent comme 1 ;
- **paire automatique sans point** (corrélation de phase dont aucun point de contrôle n'a passé la NCC, anciens checkpoints) : poids **médian** des paires automatiques qui ont des points, 1 s'il n'y en a aucune. C'est la mesure la moins vérifiable : elle ne doit pas peser plus qu'une paire ordinaire ;
- **paire saisie à la main** (`PairMatches::source == Manual`, posé par `manual-matches`) : `MANUAL_PAIR_WEIGHT_FACTOR` (10) × le plus fort poids automatique (1 s'il n'y en a aucun), sans facteur de nombre de points, car l'opérateur en saisit souvent un seul. Elle n'est jamais retirée ni dépondérée par Huber : une paire automatique qui la contredit cède.

C'est le seul endroit où le poids est calculé : le solveur n'ayant qu'à recevoir `RelativeTilePosition::weight` et `isRejectable`. Le marqueur `source` est le début de #326 ; le reste de #326 n'est pas fait.

### Tuiles isolées

Une tuile (ou un groupe de tuiles reliées entre elles) qu'aucune paire ne relie à la référence ne fait plus échouer le step. Le solveur place chaque groupe dans son propre repère (sa tuile de plus petit indice en (0, 0)), puis `PositioningNs::placeComponentsOnGrid()` le ramène dans le repère de la mosaïque :

- **position nominale** d'une tuile : `(colonne × largeur × (1 − overlap), ligne × hauteur × (1 − verticalOverlap))`, avec la taille de la tuile de référence ;
- un groupe ayant une **voisine de grille déjà placée** (droite, gauche, dessus, dessous) est translaté de la moyenne de ce qu'elles prédisent : position de la voisine + écart nominal. La propagation part de la composante de référence, et un groupe placé sert de voisine aux suivants ;
- un groupe sans aucune voisine placée est aligné, en moyenne, sur la grille nominale, décalée du décalage moyen (position − position nominale) de la composante de référence. La propagation reprend alors depuis lui avant d'aligner un autre groupe : ses voisins de grille se posent contre lui plutôt que sur la grille.

La forme interne d'un groupe (ses propres paires) est gardée. Les tuiles concernées sont listées dans `isolatedTiles` : leur position est une estimation, à vérifier ou à corriger par une saisie manuelle.

## Écart de chaque paire après ajustement

Une fois les positions calculées, le step mesure, pour chaque paire utilisée, l'écart entre la translation mesurée et celle des positions ajustées :

```
résidu = (translationX, translationY) - (positionB - positionA)
```

Il le publie dans `pairResiduals`, une entrée `DataNs::PairResidual` (`core/data/pair_residual.h`) par paire utilisée, dans l'ordre des paires de `matches` :

- `tileIdA`, `tileIdB` : identifiants numériques des deux tuiles, comme dans `PairMatches` ;
- `residual` : `(rx, ry)`, en pixels de pleine résolution ;
- `residualNorm` : la norme de `residual`.

Un grand résidu indique une mesure en contradiction avec les autres : la paire est à vérifier. Les paires retirées (`rejectedPairs`) ont aussi leur entrée, avec leur écart à la solution finale ; les paires ignorées (`failures`) n'en ont pas. Les paires internes à un groupe isolé ont l'écart calculé dans ce groupe. Sans boucle dans le graphe des paires (par exemple une ligne de tuiles), chaque paire est la seule à relier ses deux tuiles et son résidu vaut 0. Le résidu mesure donc l'incohérence entre les mesures, pas l'erreur réelle de position.

Le type `PairResiduals` a sa sérialisation de checkpoint, enregistrée par le constructeur du step (`CheckpointClass::registerType`). Le fichier `pairResiduals.json` contient une entrée par paire :

```json
[ { "tileIdA": 0, "tileIdB": 1, "residual": [-1.0, 0.0], "residualNorm": 1.0 } ]
```


## Erreurs

Une paire faisant référence à une tuile inconnue, à elle-même ou à une translation non finie est ignorée et enregistrée dans `failures` : `{idA, idB, reason}`.

Un graphe déconnecté ne fait plus échouer le step : les tuiles non reliées à la référence sont placées sur la grille nominale et listées dans `isolatedTiles` (voir [Tuiles isolées](#tuiles-isolées)). Une tuile unique est placée à l'origine même sans paire. Les entrées `tiles` et `matches` restent obligatoires, avec un tableau de paires vide dans ce cas.

Le step échoue (`false`, raison dans `error`) pour une entrée manquante, une liste de tuiles vide, nulle ou à identifiants dupliqués, une référence inconnue, un paramètre hors bornes, ou si la résolution numérique échoue.

Les sorties de l'exécution précédente sont vidées au début de chaque appel, y compris dans le DataStore. Aucun résultat partiel n'est publié en cas d'échec. Il n'y a pas de journal contenant les listes de points ou les positions complètes.

## Exemple JSON

À insérer après un step produisant `matches` :

```json
{
  "name": "absolute-pos",
  "parameters": [
    { "valueType": "int", "name": "referenceTileId", "value": -1 },
    { "valueType": "float", "name": "overlap", "value": 0.2 },
    { "valueType": "float", "name": "verticalOverlap", "value": 0.0 },
    { "valueType": "int", "name": "huberIterations", "value": 10 },
    { "valueType": "float", "name": "huberThreshold", "value": 2.5 },
    { "valueType": "float", "name": "rejectionThreshold", "value": 10.0 }
  ]
}
```

Un paramètre absent garde sa valeur par défaut : un ancien script qui ne donne que `referenceTileId` reste valide. Les fichiers de checkpoint (`positions.json`, `pairResiduals.json`) n'ont pas changé de format ; comme la liste des paramètres du step a changé, un checkpoint d'`absolute-pos` écrit avant #327 n'est plus reconnu à la reprise, et le step est refait (quelques millisecondes), avec les steps suivants.

`buildPipeline()` vérifie que `tiles` et `matches` ont été produits en amont avec les bons types. La configuration complète exportée par le step ajoute automatiquement ses `inputs` et `outputs`.

## Vérification

Les tests synthétiques (`tests/steps/test_absolute_pos_step.cpp`) couvrent les translations horizontales et verticales signées, une boucle incohérente, une référence explicite, les paires invalides ignorées, le nettoyage des résultats après un échec, la tuile unique, les entrées et paramètres invalides et l'enregistrement JSON. Ils vérifient aussi la restauration des positions et des écarts par checkpoint, les bornes du paramètre entier, des noms de fichiers libres, la stabilité de la référence après permutation des tuiles et le chaînage JSON avec un matcher existant.

Pour #327 :

- grille 3 × 3 dont la tuile centrale n'a aucune paire : succès, tuile listée dans `isolatedTiles`, posée à sa position nominale ; tuile de coin isolée quand le pas réel diffère du nominal : moyenne des prédictions de ses voisines ;
- grille 4 × 4 bruitée (0,3 px) avec une paire fausse de 200 px, à chacune des 16 places hors des coins : paire retirée et listée, résidu médian des autres sous 1 px, positions à moins d'1 px de la vérité ;
- sans aberrant ni score, positions identiques à 1e-6 px près aux moindres carrés à poids égaux de l'ancienne SVD ;
- poids : une paire de 32 points de confiance 0,9 l'emporte sur une paire contradictoire de 2 points de confiance 0,3, sans qu'aucune soit retirée (rien d'autre ne dit laquelle est fausse) ; au niveau du solveur, poids 9 contre 1 ;
- une paire sans point prend le poids médian (10,8 px attendus, 11,1 px avec l'ancien poids 1) ;
- la confiance de paire de `vote-2d` multiplie le poids : à points identiques, confiances 0,8 et 0,2 donnent 10,2 px au lieu de 10,5 px ;
- une paire manuelle d'un seul point l'emporte sur une paire automatique de 32 points qui la contredit, sans être retirée ; deux saisies manuelles contradictoires sont gardées toutes deux et listées dans `manualPairsInConflict` ; au niveau du solveur, une mesure non rejetable n'est ni dépondérée ni retirée ;
- solveur : une paire n'est retirée que si son écart la désigne (boucle seule de 4 paires qui ne se ferme pas à 23 px : rien n'est retiré ; grille 3 × 2 : une paire fausse au milieu, vérifiée par deux boucles, est retirée, la même sur le bord d'une tuile de coin ne l'est pas, et la paire juste du milieu, même faible, n'est pas retirée à sa place ; grille 4 × 4 : une paire fausse que plusieurs boucles vérifient est retirée malgré un conflit ambigu sur un coin ; deux mesures contradictoires seules à relier une tuile sont gardées toutes deux) ; composantes résolues chacune dans son repère, aucune tuile déconnectée par un retrait, résidus recalculés après chaque paire retirée (10, 12 et 200 px : seule 200 part, 11 px), groupe isolé placé contre sa voisine de grille ou sur la grille décalée, puis groupe suivant placé contre ce dernier.

`ManualMatchesStep.AddedPairReconnectsATileForAbsolutePos` vérifie qu'une tuile isolée est signalée, puis replacée par une paire saisie à la main.

```sh
ctest --test-dir build --output-on-failure -R 'AbsolutePosStep|PositionSolver'
```

Le step s'appuie sur le contrat `PairMatches` produit par l'appariement et filtré/enrichi en amont par `vote-2d` et `manual-matches`.
