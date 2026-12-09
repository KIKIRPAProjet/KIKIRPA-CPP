# FusionStepClass

Code : [fusion_step.h](../../include/backend/steps/fusion_step.h) / [fusion_step.cpp](../../src/backend/steps/fusion_step.cpp), namespace `StepsNs`. S'appuie sur `IONs::TiledTiffWriterClass` ([core/TiledTiffWriter.md](../core/TiledTiffWriter.md)), `IONs::PyramidalTiffReaderClass` ([core/PyramidalTiff.md](../core/PyramidalTiff.md)) et `BrightnessEqualizationNs::OutputClass::correctRegion` ([BrightnessEqualization.md](../algorithms/brightness_equalization/BrightnessEqualization.md)).

**Assemblage** : fabrique l'image finale de la mosaïque, en pleine résolution, **bloc par bloc**. Chaque pixel garde les détails de la tuile dont le territoire (calculé par `graphcut`) le contient, corrigé en intensité. Dans une bande de 24 pixels autour du contact entre deux territoires, la basse fréquence de luminance est fondue progressivement ; les détails haute fréquence restent ceux de la tuile propriétaire. Chaque bloc de 512 × 512 est écrit sur disque dès qu'il est calculé : la mosaïque entière n'est jamais en mémoire.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Entrée | `positions` | `Positions` | `std::vector<DataNs::TilePositionData>` | `absolute-pos` |
| Entrée | `territories` | `Territories` | `std::vector<DataNs::TileTerritory>` | `graphcut` |
| Entrée facultative | `intensityCorrection` | `IntensityCorrection` | `DataNs::IntensityCorrection` | `intensity-correction`, si placé avant |
| Sortie | `mosaic` | `Mosaic` | `DataNs::Mosaic` | `export` |

- **Lit** dans `tiles` le TIFF pyramidal de chaque tuile (`getTiff()`), niveau 0 seulement, **région par région** : pour chaque bloc, uniquement l'intersection tuile / bloc, et seulement si le territoire de la tuile touche cette intersection. Le nom du fichier source (`getSource()`) sert à retrouver la position ; l'image source n'est pas relue.
- **Lit** dans `positions` la position de chaque tuile, retrouvée par l'identifiant de la tuile (`tileId` = `TileClass::getId()`), comme `graphcut`. Le nom du fichier n'est pas lu. La rotation est ignorée, comme dans `graphcut`.
- **Lit** dans `territories` les polygones et les trous de chaque tuile (`tileIndex` = place dans `tiles`).
- **Lit**, si la clé existe, `intensityCorrection` : `tileGains`, `fieldStrength`, `isolatedTileIndices`. Elle n'est pas déclarée dans `inputs`, parce que le moteur n'a pas d'entrée facultative : la déclarer imposerait `intensity-correction` dans tout pipeline.
- **Écrit** dans `mosaic` les chemins de trois TIFF tuilés et `canvasSize` :

| Fichier | Type | Contenu |
|---|---|---|
| `mosaic_image.tif` | `CV_16UC3`, **RGB** | pixels corrigés |
| `mosaic_provenance.tif` | `CV_16UC1` | `TileClass::getId()` de la tuile d'où vient le pixel ; 0 là où le masque vaut 0 |
| `mosaic_mask.tif` | `CV_8UC1` | 255 = pixel fourni par une tuile, 0 = aucun territoire |

`getResult()` : `image` (chemin), `canvasSize`, `blockCount`, ou `error`.

## Paramètre

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `cacheDirectory` | string | vide | dossier de cache du projet (`core/io/work_directory.h`) : les trois TIFF vont dans `<cacheDirectory>/mosaic/`, à côté des pyramides d'`import` (`<cacheDirectory>/pyramids/`), créé si besoin. Vide : `<travail>/.cache/_default/mosaic/`. Jamais dans le dossier des images (issue #204). Il faut de la place sur ce disque : l'image seule fait environ 6 octets par pixel avant compression |

**Dossier.** Il ne dépend que de `cacheDirectory`, et non plus des tuiles : l'empreinte des trois fichiers est donc connue avant le premier `execute()`, et une reprise dans un nouveau processus saute `fusion` tant qu'ils n'ont pas changé. L'interface donne le cache du projet ; la ligne de commande, celui du script quand le script n'en donne pas.

## Fonctionnement

1. **Placement** : les coins des tuiles sont calculés par `DataNs::computeMosaicCorners` ([mosaic_corners.h](../../include/backend/core/data/mosaic_corners.h)), **la même fonction que `graphcut`** : le minimum des positions est soustrait sans être arrondi, puis chaque coin est arrondi au pixel (`cvRound`). Les territoires sont dans ce repère. La tuile la plus à gauche est en x = 0, la plus haute en y = 0, et la mosaïque mesure `max(coin + taille)` des tuiles : aucune ligne ni colonne vide sur les bords haut et gauche.
2. **Grille** : des blocs de `DataNs::BLOCK_SIZE` (512) depuis (0, 0), ligne par ligne ; ceux des bords droit et bas sont plus petits.
3. **Un bloc** (`renderBlock`) : pour chaque tuile qui chevauche le bloc,
   - le territoire est dessiné sur l'intersection, polygone par polygone (`cv::drawContours`, avec la règle de `GraphCutSeamFinderClass::verifyTiling` : un trou est vidé mais son contour appartient au territoire) ;
   - s'il touche l'intersection, la région est lue par `IONs::TilePixelReaderClass` — dans l'image de l'œuvre si elle sait servir une région de sa pleine résolution, sinon dans le TIFF du cache ([TilePixelReader.md](../core/TilePixelReader.md)) —, divisée par `tileGains[i] · exp(fieldStrength · r²)` avec `OutputClass::correctRegion` (r² calculé dans le repère de la tuile entière ; tuile isolée : non corrigée), puis copiée sous le masque. Depuis le 24/11/2026 il n'y a plus d'échange de canaux ici : le TIFF pyramidal contient déjà du RGB (un niveau de gris est étalé sur trois canaux, un canal alpha est laissé de côté) ;
   - provenance et masque sont remplis au même endroit.
   - après composition, les pixels valides de provenance de deux tuiles en contact délimitent la couture. La luminance corrigée de chaque tuile est filtrée séparément (gaussienne, σ = 8), puis ses basses fréquences sont mélangées selon la distance au contact, sur 24 pixels de chaque côté. Le fondu s'atténue aussi jusqu'à zéro aux limites du chevauchement disponible ; si plusieurs coutures influencent un pixel, leurs corrections sont normalisées par la somme continue de leurs poids, avec un dénominateur minimal de 1. La correction de luminance est ajoutée aux trois canaux du pixel propriétaire : ses détails et sa provenance restent inchangés, et les pixels sans territoire restent à zéro. Un halo de 48 pixels autour du bloc garantit le même résultat de part et d'autre des limites de blocs ; seul le centre du bloc est écrit.
4. **Écriture** : le bloc est écrit aussitôt dans les trois fichiers, puis oublié. Les fichiers sont sous un nom temporaire jusqu'à la fin ; en cas d'échec, les temporaires sont supprimés.

**Tuiles acceptées** : 8 ou 16 bits par canal, 1, 3 ou 4 canaux (le niveau de gris est recopié sur les trois canaux, l'alpha est abandonné). Les tuiles 8 bits sont multipliées par 257 (255 → 65535) : la mosaïque est toujours en 16 bits.

Ce travail reprend la logique de rendu par bloc et de masque de territoire (polygones avec trous) des PR #69 et #112.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `result["error"]` (en anglais, préfixée par `fusion:`), si :

- une entrée manque ;
- il n'y a aucune tuile, ou pas autant de positions (ou de gains) que de tuiles ;
- une tuile n'a pas de position (aucune position avec son identifiant) ;
- une tuile n'a pas de TIFF pyramidal, ou son identifiant dépasse 65535 (provenance sur 16 bits) ;
- un territoire désigne une tuile inexistante, ou un gain n'est pas strictement positif ;
- un TIFF de tuile ne peut pas être lu, ou un fichier de sortie ne peut pas être écrit.

Au début de `execute()`, `mosaic` est remplacé par une description vide : après un échec, l'ancienne mosaïque n'est plus publiée. Si l'écriture échoue pendant la fermeture des trois fichiers, ceux déjà renommés restent sur le disque ; l'empreinte a changé, le step sera refait.

## Checkpoint

`Mosaic` est sérialisé dans `pipelineTypes()` ; les pixels restent dans les TIFF.

```json
{ "imagePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_image.tif",
  "provenancePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_provenance.tif",
  "maskPath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_mask.tif",
  "canvasSize": [17400, 6810] }
```

`externalInputsFingerprint()` suit l'existence, la taille et la date des trois fichiers : si l'un disparaît ou change, le checkpoint est périmé et l'assemblage est refait à la reprise.

**Reprise dans un nouveau processus.** Le dossier ne dépend que de `cacheDirectory`, jamais des tuiles : l'empreinte des trois fichiers est donc connue **avant** que le moteur restaure les données (`resolveStart`). Tant que les trois fichiers du cache n'ont pas changé, une reprise saute `fusion` et garde la mosaïque déjà écrite ; s'ils ont été supprimés (« Libérer l'espace ») ou modifiés, l'assemblage est refait.

## Mémoire

Par bloc : la zone de travail (au plus 608 × 608 pixels, avec le halo), les régions corrigées lues pour les tuiles en contact, leurs luminances basse fréquence, les distances aux coutures et les accumulateurs de correction, ainsi qu'un bloc de tampon par writer. La mémoire ne dépend ni de la taille de la mosaïque ni de celle des tuiles. Le TIFF d'une tuile est rouvert à chaque lecture (`readRegion` ouvre et ferme le fichier).

## Limites

- La fondue concerne uniquement la basse fréquence de luminance ; la chrominance et les détails haute fréquence proviennent toujours de la tuile propriétaire.
- La rotation des positions est ignorée (comme `graphcut`, et `absolute-pos` donne toujours 0).
- Un checkpoint `graphcut` écrit avant le passage à `DataNs::computeMosaicCorners` (minimum arrondi vers le bas) peut avoir des territoires décalés d'un pixel par rapport aux coins actuels. Le moteur ne le détecte pas : refaire `graphcut` (`startFromStep`) pour un run commencé avant.
- Deux pipelines lancés en même temps **sur le même dossier d'images** avec le dossier par défaut écriraient au même endroit.
- `fusion` dépose un fichier vide `.fusion-cache` (`DataNs::MOSAIC_CACHE_MARKER`) dans le dossier des trois TIFF : c'est à lui, et non au nom du dossier, qu'`export` reconnaît un cache qu'il peut supprimer (`removeMosaicCache`).

## Tests

`tests/steps/test_fusion_step.cpp` (images synthétiques 16 bits, TIFF pyramidaux dans un dossier temporaire) :

- pixels, provenance et masque des deux côtés d'une couture connue, canaux en RGB ;
- transition de luminance adoucie dans la bande de couture, détails fins conservés, pixels hors bande inchangés ;
- fondu nul aux bords d'un chevauchement étroit, normalisation continue aux intersections de coutures, pixels non couverts inchangés ;
- positions négatives : même mosaïque après une translation commune ;
- mosaïque de 700 × 600 (2 × 2 blocs, blocs de bord), provenance comparée pixel par pixel et pixels hors bande vérifiés ;
- contour d'un trou attribué au territoire qui l'entoure ;
- division par le gain, tuile isolée non corrigée, tuiles 8 bits passées en 16 bits ;
- échecs : position manquante (aucune mosaïque publiée, aucun fichier) ; un nom de fichier libre est accepté ;
- `graphcut` utilise les mêmes coins (`processImages`), et une origine fractionnaire et négative (-12,005) ne laisse ni colonne 0 vide ni pixel de trop ;
- bout en bout `fusion` → `export` ; empreinte qui suit les fichiers produits ; chaînage accepté après `graphcut`, refusé sans ;
- le dossier ne dépend que de `cacheDirectory` : l'empreinte est connue avant `execute()`, y compris dans un nouveau processus.

`tests/brightness_equalization/test_region_correction.cpp` vérifie que corriger une tuile région par région redonne `correctTile`.
