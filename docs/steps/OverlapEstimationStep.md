# OverlapEstimationStepClass

Code : [`include/backend/steps/overlap_estimation_step.h`](../../include/backend/steps/overlap_estimation_step.h), [`src/backend/steps/overlap_estimation_step.cpp`](../../src/backend/steps/overlap_estimation_step.cpp).
Algorithme : [OverlapEstimation.md](../algorithms/stitching/overlap_estimation/OverlapEstimation.md).

Mesure, pour chaque paire de tuiles voisines, la position de B par rapport à A **au pixel près** et le recouvrement réel qui s'en déduit, puis en tire la zone commune aux deux tuiles. C'est la *première passe* commune aux trois méthodes d'appariement : elle remplace le recouvrement nominal (`overlap`) par un recouvrement mesuré, sur lequel `phase-correlation`, `sift` et `lightglue` peuvent ensuite travailler.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Sortie | `overlapEstimates` | `OverlapEstimates` | `DataNs::OverlapEstimates` | `phase-correlation`, `sift`, `lightglue` (s'ils viennent après, voir [Qui lit cette sortie](#qui-lit-cette-sortie)) |

Ce que le step **lit** de `tiles` : l'identifiant de chaque tuile, ses voisines de droite et du dessous (`getRight()`, `getBottom()`), et **les pixels des deux tuiles de chaque paire**, à pleine résolution et en RGB, par `PhaseCorrelationStepClass::readPixels(tile, 0)` (donc par le cache quand il contient le niveau demandé ; au niveau 0 un cache réduit n'a rien à servir, et les pixels viennent alors de l'image de l'œuvre, voir [TilePixelReader.md](../core/TilePixelReader.md)).

Ce qu'il **écrit** dans `overlapEstimates` : une entrée par paire mesurée, avec

- `tileIdA`, `tileIdB` : les identifiants des deux tuiles, A étant celle dont B est la voisine ;
- `direction` : `right` ou `bottom`, le lien par lequel la paire a été trouvée ;
- `estimate.translationBInA` : le coin haut-gauche de B dans le repère de A, en pixels de pleine résolution, au pixel près ;
- `estimate.overlapFraction` : le recouvrement réel, en fraction de la tuile dans le sens du déplacement ;
- `estimate.peakRatio` : le rapport pic / second pic de la mesure, c'est-à-dire sa confiance ;
- `commonAreaInA`, `commonAreaInB` : la zone commune dans le repère local de chaque tuile, de même taille des deux côtés, en pixels de pleine résolution.

Sans correction manuelle, toutes les paires voisines doivent être mesurées : si une seule reste sans recouvrement trouvé (après recalage), le step échoue et rien n'est publié (voir [Erreurs](#erreurs)). Une paire dont l'utilisateur a saisi les points d'alignement fait exception : le step réussit sans elle, la garde dans `failures` et ne la publie pas dans `overlapEstimates` (voir [Paires corrigées à la main](#paires-corrigées-à-la-main)). Un run réussi peut donc avoir des `failures` et des paires absentes de la sortie.

`getResult()` :

| Clé | Contenu |
|---|---|
| `pairs` | nombre de paires effectivement estimées |
| `failures` | une entrée `{ idA, idB, dir, reason }` par paire non mesurée (`dir` : `Right` ou `Bottom`). Le step a échoué, sauf si toutes ces paires sont corrigées à la main |
| `manualPairs` | présent si des paires sans recouvrement trouvé ont des points d'alignement saisis à la main : `[{ idA, idB }, ...]` (voir [Paires corrigées à la main](#paires-corrigées-à-la-main)) |
| `overlapCalibration` | présent si un recouvrement nominal a été recalé (`[{"dir", "nominal", "calibrated", "recoveredPairs"}, ...]`) |
| `error` | présent seulement quand `execute()` renvoie `false` |

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `overlap` | `float` | `0.2` | recouvrement nominal, en fraction de la tuile : largeur des bandes sur lesquelles la mesure part. Doit être dans `]0, 1[`. Seulement les paires horizontales si `verticalOverlap` > 0 |
| `verticalOverlap` | `float` | `0.0` | recouvrement nominal des paires verticales. `0` : comme `overlap` ; sinon dans `]0, 1[` |
| `overlapCalibration` | `bool` | `true` | recalage du recouvrement nominal par direction, comme [`phase-correlation`](PhaseCorrelationStep.md#recalage-du-recouvrement-nominal) (résultat dans `getResult()["overlapCalibration"]`) |
| `smoothingSigma` | `float` | `3.0` | sigma (px) du flou gaussien de la surface de corrélation |
| `minimumPeakRatio` | `float` | `1.5` | rapport pic / second pic minimal pour accepter une mesure |
| `railMargin` | `float` | `0.0` | écart maximal (px) toléré entre la translation mesurée et le recouvrement nominal. `0` : automatique, **10 %** de la tuile dans le sens du déplacement (au moins 48 px), le double de la corrélation de phase : cette passe est grossière, les steps d'appariement affinent ensuite (`OVERLAP_ESTIMATION_MARGIN_FRACTION`) |
| `minimumValidFraction` | `float` | `0.25` | part minimale de pixels exploitables, communs aux deux bandes |

Le type `"float"` d'un paramètre vaut `double` en C++ ([`core/config/pipeline_config.h`](../../include/backend/core/config/pipeline_config.h)) : les quatre derniers sont transmis tels quels à `PhaseCorrelationNs::Parameters`.

Ces quatre réglages sont ceux de la corrélation de phase, avec les mêmes noms que dans le step `phase-correlation` (depuis l'issue #321 ; avant, ce dernier les appelait `lissage`, `seuilRapport`, `marge`, `fractionValideMin`).

## Fonctionnement

1. Lecture de `tiles` et contrôle de `overlap` et `verticalOverlap`.
2. Recherche des paires voisines : pour chaque tuile, sa voisine de droite et celle du dessous, dédoublonnées par `{min(id), max(id)}` — une paire n'est donc mesurée qu'une fois.
3. Pour chaque paire : lecture des pixels des deux tuiles, puis `OverlapEstimatorClass::estimate` sur les bandes de recouvrement nominal.
4. `OverlapEstimatorClass::computeCommonAreas` convertit la translation mesurée en deux rectangles de même taille, un par repère local.
5. Recalage (si `overlapCalibration`) : les paires refusées d'une direction dont le recouvrement a été recalé sont estimées une seconde fois.
6. Arrêt si une paire reste sans recouvrement trouvé ; sinon publication des paires mesurées sous `overlapEstimates`.

Une paire dont la mesure échoue, ou dont la zone commune est vide, est inscrite dans `failures`. Les autres paires sont tout de même mesurées (pour donner la liste complète), puis le step **s'arrête**.

## Paires corrigées à la main

Quand le step s'arrête, l'utilisateur peut saisir les points d'alignement des paires en cause dans l'interface : ils vont dans le paramètre `corrections` de [`manual-matches`](ManualMatchesStep.md), placé plus loin dans le script. `buildPipeline` lit ces corrections et donne au step la liste des paires corrigées (`ManualPairsAwareClass::setManuallyCorrectedPairs`, [`steps/manual_pairs_aware.h`](../../include/backend/steps/manual_pairs_aware.h)), ainsi qu'aux steps d'appariement. Une paire de cette liste dont le recouvrement n'est pas trouvé **n'arrête pas** le step : elle reste dans `failures`, est citée dans `manualPairs` et n'est pas publiée dans `overlapEstimates`. L'appariement la mesure alors au recouvrement nominal, puis `manual-matches` remplace sa mesure par les points saisis.

Cette liste n'est **pas** un paramètre du step : ajouter ou modifier une correction ne rend pas invalide le checkpoint d'`overlap-estimation`, et le calcul peut toujours reprendre à `manual-matches`. À la reprise, le compte rendu restauré est revérifié avec la liste du moment (`checkRestoredResult`) : si une paire de `failures` n'a plus de correction, le calcul s'arrête sur ce step avec le même message qu'une mesure, sans le refaire ni perdre son checkpoint. Déplacer des points sur les mêmes paires ne change rien : les estimations sauvegardées restent utilisées.

Les steps d'appariement (`phase-correlation`, `sift`, `lightglue`) reçoivent la même liste. S'ils ne mesurent aucune paire, ils continuent avec une liste `matches` vide quand au moins une paire est corrigée à la main (`manual-matches` fournit alors les paires) ; sinon ils échouent comme avant (« no pair could be measured »). À la reprise, une liste vide gardée grâce à des corrections retirées depuis arrête aussi le calcul.

Le format du checkpoint est passé à la version 1 (`dir` dans `failures`, paires manquantes tolérées seulement si corrigées) : un checkpoint plus ancien est refait.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `getResult()["error"]`, quand :

- aucun `DataStoreClass` n'est attaché ;
- `overlap` est hors de `]0, 1[`, ou `verticalOverlap` n'est ni `0` ni dans `]0, 1[` ;
- la liste de tuiles contient une tuile nulle ;
- les pixels d'une tuile ne peuvent pas être lus ;
- aucune paire voisine n'existe (`tiles` isolées ou vide) ;
- **au moins une** paire n'a pas pu être estimée, même après recalage, et n'a pas de points d'alignement saisis à la main. `error` liste alors, par direction, les paires en cause et demande d'augmenter le recouvrement horizontal ou vertical (avec sa valeur actuelle) dans l'onglet Grille ; les raisons détaillées sont dans `failures`. Exemple :

  ```
  overlap-estimation : le recouvrement n'a pas été trouvé pour certaines paires de tuiles.
  - Paires horizontales (0-1, 2-3) : augmentez le recouvrement horizontal (actuellement 20 %).
  2 paire(s) sur 4 sans recouvrement ni points d'alignement saisis. Augmentez le recouvrement dans l'onglet Grille, ou saisissez les points d'alignement de ces paires, puis relancez l'assemblage.
  ```

## Checkpoint

Nouveau type `OverlapEstimates`, déclaré dans [`core/checkpoint/checkpoint_types.cpp`](../../src/backend/core/checkpoint/checkpoint_types.cpp). Fichier écrit : `overlapEstimates.json`.

Un `peakRatio` infini (lorsque le test du second pic est sauté) est écrit `null` dans `overlapEstimates.json` et restauré en `+infinity` au chargement.

```json
[
  {
    "tileIdA": 0,
    "tileIdB": 1,
    "direction": "right",
    "translationX": 319.875,
    "translationY": -0.03125,
    "overlapFraction": 0.1875,
    "peakRatio": 2.5,
    "commonAreaInA": [320, 0, 80, 300],
    "commonAreaInB": [0, 0, 80, 300]
  }
]
```

## Mémoire

Le step garde **deux tuiles à pleine résolution** en mémoire pendant la mesure d'une paire, puis les libère : avec des tuiles de 400 Mo, le pic est d'environ deux tuiles, comme `phase-correlation`.

En revanche, une tuile est **relue une fois par paire à laquelle elle appartient** : au centre d'une grille, la même tuile est lue quatre fois depuis le disque. Sur une grille 10×10 (180 paires voisines), cela fait 360 lectures à pleine résolution. Deux pistes, non faites : mémoriser l'image de la tuile courante le temps de ses paires, et estimer à un niveau réduit (`readPixels` prend déjà un niveau, une mesure au pixel près n'a pas besoin de la pleine résolution, et depuis le 24/11/2026 un niveau réduit est lu directement dans le cache — la seconde piste coûte donc un paramètre et rien d'autre).

## Tests

[`tests/steps/test_overlap_estimation_step.cpp`](../../tests/steps/test_overlap_estimation_step.cpp), label `unit` : échec sans `DataStore`, `overlap` invalide, paire horizontale, paire verticale, grille 2×2 (quatre paires), arrêt quand un recouvrement n'est pas trouvé (`StopsWhenAnOverlapIsNotFound`), poursuite quand les paires manquantes ont des points saisis (`ContinuesWhenTheMissingPairsHaveManualPoints`, `StillStopsForAMissingPairWithoutManualPoints`), transmission des paires corrigées par `buildPipeline` (`BuildPipelineSharesManualCorrections`), revérification à la reprise (`RestoredResultIsRecheckedWithTheCurrentCorrections`), appariement vide toléré seulement avec des corrections (`EmptyMatchesContinueOnlyWithManualPairs`), et aller-retour `importConfig` de la configuration par défaut.

L'aller-retour sauvegarde → chargement du type `OverlapEstimates` est couvert par `Reprise.TypesDuPipeline` dans [`tests/core/test_reprise.cpp`](../../tests/core/test_reprise.cpp).

Non couvert : données réelles, mesure à un niveau réduit, tuiles de taille réelle (temps et mémoire mesurés nulle part).

## Qui lit cette sortie

Quand `overlap-estimation` est placé avant l'appariement, les trois steps d'appariement partent de la translation mesurée, paire par paire (fonctions `findOverlapEstimates` et `findEstimatedTranslation` de `steps/matching_step_utils`) :

- `phase-correlation` la ramène au niveau `level`, puis la donne à l'algorithme dans `DataNs::PairContext::estimatedTranslation`. Il cherche alors le décalage autour de cette translation, au lieu de partir du recouvrement nominal ;
- `sift` et `lightglue` prennent la zone commune qu'elle donne, au lieu de refaire leur propre première passe.

Une paire absente de `overlapEstimates` (step absent du script, ou paire non mesurée mais corrigée à la main) garde l'ancien comportement : recouvrement nominal pour `phase-correlation`, première passe interne pour `sift` et `lightglue`. Sans ce step dans le script, rien ne change.

`overlapEstimates` n'est pas une entrée déclarée de ces steps : un script sans `overlap-estimation` reste valide. C'est donc l'ordre du script qui compte : `overlap-estimation` doit venir **avant** l'appariement.

## Limites
- Le step appelle `PhaseCorrelationStepClass::readPixels`, donc un step en appelle un autre, ce que [CONVENTIONS.md §8](../CONVENTIONS.md#8-structure-du-code) écarte : la lecture des pixels d'une tuile devrait remonter dans un utilitaire partagé.
