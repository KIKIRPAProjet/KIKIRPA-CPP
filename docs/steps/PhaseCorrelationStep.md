# PhaseCorrelationStepClass

Code : `steps/phase_correlation_step.h` / `.cpp` (namespace `StepsNs`). Nom dans le script : `phase-correlation`.

Mesure par corrélation de phase la position de chaque tuile par rapport à ses voisines de droite et du dessous (algorithme : [PhaseCorrelationMatcherClass](../algorithms/stitching/phase_correlation/PhaseCorrelation.md)). Le résultat est **toujours en pixels de pleine résolution**, même si l'analyse est faite sur un niveau réduit.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Sortie | `matches` | `PairMatches` | `std::vector<DataNs::PairMatches>` | `vote-2d`, `manual-matches`, `absolute-pos`, `intensity-correction` |

- **Lit** dans chaque fiche de `tiles` : l'identifiant, les voisines de droite et du dessous, et les pixels au niveau `level` via `readPixels(tile, level)` (`IONs::readTileLevel`, directement depuis le cache pyramidal quand il existe ; voir « Lecture des pixels »).
- **Lit aussi**, si le pipeline en contient (step `overlap-estimation` placé avant), `overlapEstimates` : la translation mesurée de chaque paire, ramenée au niveau `level`, sert de point de départ à la mesure au lieu du recouvrement nominal `overlap`. Ce n'est pas une entrée déclarée : sans elle, le step fonctionne comme avant ([OverlapEstimationStep.md](OverlapEstimationStep.md#qui-lit-cette-sortie)).
- **Écrit** dans `matches` une entrée par paire réussie (une tuile A et sa voisine de droite ou du dessous, B) : `tileIdA`, `tileIdB`, `direction`, les points locaux `pointsInA` ↔ `pointsInB` (au plus `maximumPointCount` ; aucun si la zone commune est trop petite ou si `maximumPointCount = 0`) avec la NCC de chacun dans `confidenceScores`, et la translation de B dans A (`translationX`, `translationY`). Les coordonnées sont en pixels de pleine résolution, dans le repère de chaque tuile entière. Une paire en échec n'y figure pas : elle est dans `failures`.

Les signes et les axes sont détaillés dans « Conventions ».

`getResult()` : `pairs`, `level`, `failures` (tableau `{idA, idB, reason}`, omis s'il est vide), `confidence` (une entrée par paire, voir § Confiance), `overlapCalibration` (si un recouvrement a été recalé, voir § Recalage), `error`.

**Paramètres** : `overlap` (0.2 ; seulement les paires horizontales si `verticalOverlap` > 0), `verticalOverlap` (0 = comme `overlap`), `overlapCalibration` (`bool`, `true` : § Recalage), `level` (0 = pleine résolution, n = 1/2ⁿ, de 0 à 3), et les paramètres de `PhaseCorrelationNs::Parameters` ([PhaseCorrelation.md §5](../algorithms/stitching/phase_correlation/PhaseCorrelation.md#5-paramètres)) : `smoothingSigma` (`float`, `3.0`), `minimumPeakRatio` (`float`, `1.5`), `localSmoothingSigma` (`float`, `1.5`), `maximumLocalDeviation` (`float`, `5.0`), `minimumPointSpacing` (`int`, `20`), `railMargin` (`float`, `0.0` = auto 5 %), `minimumValidFraction` (`float`, `0.25`), `maximumPointCount` (`int`, `10`), `patchSize` (`int`, `64`), `upsamplingFactor` (`int`, `10` : grille au 0,1 px affinée par parabole), et les contrôles de confiance (§ Confiance). Ce sont les mêmes noms qu'`overlap-estimation`. Un paramètre absent du JSON prend sa valeur par défaut. Les longueurs en px sont en pixels **du niveau analysé** : à un niveau réduit, réduire `patchSize`, par exemple à `max(16, 64 / 2ⁿ)`, sinon aucun point local n'est trouvé.

**Anciens noms** (avant l'issue #321) : `niveau`, `lissage`, `seuilRapport`, `lissageLocal`, `ecartMax`, `espacementMin`, `marge`, `fractionValideMin`, `nbPoints`, `fenetre`, `facteurDft`. Un script ou un projet enregistré qui les emploie s'ouvre encore : `PhaseCorrelationStepClass::importConfig` les renomme avant la lecture (correspondance dans [MIGRATION_REORGANISATION.md §16](../MIGRATION_REORGANISATION.md#16-corrélation-de-phase--coût-et-cas-limites-issue-321)). `facteurDft` = 100, l'ancien défaut écrit dans chaque projet, est relu comme le nouveau défaut (10). Le script réécrit porte les nouveaux noms ; le checkpoint du step, enregistré avec les anciens, est jugé périmé une fois et refait.

## Conventions

- **Ordre** : pour chaque tuile A, sa voisine de droite puis celle du dessous (B). `direction` = position de B par rapport à A (`Right` ou `Bottom`).
- **Axes** : repère de A, origine au centre du pixel haut-gauche, x vers la droite, y vers le bas.
- **Signe** : `(translationX, translationY)` = coin haut-gauche de B dans A ; `pointsInA[i] − pointsInB[i] ≈ (translationX, translationY)`.
  - `Right` : `translationX > 0`, `translationY < 0` si B est plus haute que A.
  - `Bottom` : `translationY > 0`, `translationX < 0` si B est décalée vers la gauche.

## Résolution réduite

Au niveau n (s = 2ⁿ) : translation × s ; point `p ↦ (p + 0,5)·s − 0,5`.

| Niveau | Tolérance sur la translation (px pleine résolution) |
| ------ | --------------------------------------------------- |
| 0      | ±0,05                                               |
| n ≥ 1  | ±0,25·2ⁿ                                            |

La perte de précision aux niveaux réduits vient de la pyramide (moyenne 2 × 2), pas de la conversion.

## Confiance

Chaque paire mesurée passe les contrôles actifs : NCC et auto-similarité par défaut, la dispersion étant mesurée et exportée, mais pas utilisée pour rejeter. Une paire qui échoue à un contrôle est rejetée (dans `failures`, raison commençant par `confiance :`). Seuils et justification : [EtudeConfiance](../algorithms/stitching/phase_correlation/EtudeConfiance.md).

| Option | Défaut | Rejette si | Détecte | Désactiver |
|---|---|---|---|---|
| `nccMin` | 0.3 | NCC médiane des points < seuil | fond sombre, bruit | `0` |
| `dispersionMax` | 0 (désactivé) | écart médian points / translation > seuil (px du niveau analysé) | fond sombre sur une partie de la bande | `0` |
| `autosimMax` | 0.6 | auto-similarité de la zone commune de A ≥ seuil | motif répété (mesure ambiguë) | `1` |

Sans point local, deux cas :
- la zone commune est **assez grande** pour un patch, mais aucun point n'a été jugé fiable : la paire est **rejetée** (bruit) ;
- elle est **trop petite** pour un patch (moins de `2·patchSize + 2·⌈maximumLocalDeviation⌉ + 2` px), ou `maximumPointCount = 0` : la paire est **gardée** avec l'état `non_verifie`.

L'**auto-similarité** est mesurée sur la zone commune de A à la translation mesurée (en utilisant les dimensions réelles `imageB.size()` de B), réduite de moitié comme le niveau suivant de la pyramide (4 fois moins de pixels) ; le passe-haut, la marge et le voisinage exclu (±10 px) sont réduits avec elle. Jusqu'à l'issue #321, elle l'était sur la bande de recouvrement nominal, en pleine résolution.

### Indicateurs exportés

Chaque paire, gardée ou rejetée, a une entrée `PairConfidence` dans `getOutput().confidence` et dans `getResult()["confidence"]` :

```json
{ "idA": 0, "idB": 1, "dir": "Right", "etat": "fiable",
  "ncc": 0.999, "dispersion": 0.01, "autosim": 0.075,
  "points": [ { "a": [863.0, 798.0], "b": [63.01, 798.0], "ncc": 1.0 }, ... ] }
```

| Champ | Contenu |
|---|---|
| `etat` | `fiable`, `non_verifie` (gardées) ; `ambigu`, `rejete` (rejetées, raison dans `failures`) |
| `ncc` | Score de la paire : NCC médiane des points (0 à 1). `null` sans point |
| `dispersion` | Écart médian (px pleine résolution) entre `a − b` et la translation. `null` sans point |
| `autosim` | Auto-similarité de la zone commune de A (0 à 1). `null` si la zone est trop vide ou trop étroite |
| `points` | Paires de points `a` (tuile A) ↔ `b` (tuile B), px pleine résolution, avec la NCC de chacune |
| `ambiguityTestSkipped` | Présent (`true`) seulement si le second pic n'a pas pu être contrôlé : rayon du voisinage exclu trop petit, min(10, ⌊marge / 2⌋) < max(1, `smoothingSigma`) (marge du rail `railMargin`, px du niveau analysé), soit une marge sous 6 px par défaut, et toujours si `smoothingSigma` > 10, le rayon ne dépassant jamais 10 px ([PhaseCorrelation.md](../algorithms/stitching/phase_correlation/PhaseCorrelation.md#étape-1--la-translation-globale-en-deux-passes), « Contrôle de fiabilité »). La paire est gardée, mais rien ne dit qu'elle n'est pas fausse d'une période ; l'interface l'ajoute à l'état de la paire (« test du second pic non fait ») |

Pour une paire que l'algorithme n'a pas pu mesurer, tous les indicateurs sont `null` et `points` est vide.

## Recalage du recouvrement nominal

Le rail fait le même pas pour toutes les paires d'une direction. Si le recouvrement annoncé est faux (02-Philadelphia : 26 % en vertical pour 20 % annoncés), toutes les paires de cette direction sont refusées de la même façon : leur meilleur pic est **franc**, mais **hors de la marge** du rail.

Avec `overlapCalibration` (par défaut), le step regarde, direction par direction, le recouvrement réel de chaque paire : mesuré pour une paire gardée, ou indiqué par le pic franc hors marge pour une paire refusée (`PhaseCorrelationMatcherClass::getOutOfMarginPeak`). Le recouvrement de la direction est recalé (`StepsNs::calibrateOverlap`, [`matching_step_utils.h`](../../include/backend/steps/matching_step_utils.h)) seulement si :

- au moins une paire de la direction a un pic franc hors marge ;
- au moins **deux** observations s'accordent à 2 % de la tuile près avec leur médiane, et elles sont la **majorité**.

Les paires refusées de la direction sont alors mesurées une seconde fois, avec la médiane comme recouvrement nominal et la **même marge** : un pic isolé, qui ne s'accorde pas avec les autres, reste refusé. Un pic hors marge seul (une seule paire verticale, par exemple) n'est jamais cru : sur un motif répété, il peut être faux d'une période.

`getResult()["overlapCalibration"]` liste chaque direction recalée : `{"dir": "Bottom", "nominal": 0.2, "calibrated": 0.262, "recoveredPairs": 4}`. Une paire qui échoue encore garde sa première raison dans `failures`.

## Échecs

Une paire non mesurable, ou rejetée par un contrôle de confiance, est ignorée et listée dans `failures`. Le step renvoie `false` avec `error` si aucune paire ne réussit, si un paramètre est invalide, s'il n'y a pas de tuiles ou si un fichier est illisible.

## Lecture des pixels

Seul accès aux pixels : `readPixels(tile, level)`, qui délègue à `IONs::readTileLevel` : le niveau demandé est lu **dans le cache** quand celui-ci le contient — au niveau 0, un cache réduit n'a rien à servir et les pixels viennent de l'image de l'œuvre — et ils arrivent **en RGB** ([TilePixelReader.md](../core/TilePixelReader.md)). Au niveau 1, c'est 145 Mio lus au lieu des 578 de la source, sans la seconde image qu'une réduction en mémoire alloue. Sans cache (tuile fabriquée à la main), l'image source est lue puis réduite, comme avant.

Ce qui reste à faire : ne lire que la **bande** de recouvrement au lieu du niveau entier. Ce n'est pas qu'une question de lecture : l'estimateur de recouvrement découpe la bande nominale lui-même et `computeCommonAreas` travaille dans le repère de la tuile entière. Il faudrait donc que les algorithmes reçoivent une région **et son origine**, c'est-à-dire changer leur contrat — un chantier à part, au cœur de l'appariement.
