# FusionStepClass

Code : [fusion_step.h](../../include/backend/steps/fusion_step.h) / [fusion_step.cpp](../../src/backend/steps/fusion_step.cpp), namespace `StepsNs`. S'appuie sur `IONs::TiledTiffWriterClass` ([core/TiledTiffWriter.md](../core/TiledTiffWriter.md)), `IONs::PyramidalTiffReaderClass` ([core/PyramidalTiff.md](../core/PyramidalTiff.md)) et `BrightnessEqualizationNs::OutputClass::correctRegion` ([BrightnessEqualization.md](../algorithms/brightness_equalization/BrightnessEqualization.md)).

**Assemblage** : fabrique l'image finale de la mosaïque, en pleine résolution, **bloc par bloc**. Chaque pixel est pris dans la tuile dont le territoire (calculé par `graphcut`) le contient, corrigé en intensité. Chaque bloc de 512 × 512 est écrit sur disque dès qu'il est calculé : la mosaïque entière n'est jamais en mémoire.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Entrée | `positions` | `Positions` | `std::vector<DataNs::TilePositionData>` | `absolute-pos` |
| Entrée | `territories` | `Territories` | `std::vector<DataNs::TileTerritory>` | `graphcut` |
| Entrée facultative | `intensityCorrection` | `IntensityCorrection` | `DataNs::IntensityCorrection` | `intensity-correction`, si placé avant |
| Sortie | `mosaic` | `Mosaic` | `DataNs::Mosaic` | `export` |

- **Lit** dans `tiles` la pleine résolution, dans la source ou dans le cache selon la disposition de la pyramide, **région par région**. Chaque bloc ne parcourt que les tuiles candidates et ne lit que les régions dont il retient des pixels. Le nom du fichier source ne sert jamais à retrouver une position.
- **Lit** dans `positions` la position de chaque tuile, retrouvée par l'identifiant de la tuile (`tileId` = `TileClass::getId()`), comme `graphcut`. Le nom du fichier n'est pas lu. La rotation est ignorée, comme dans `graphcut`.
- **Lit** dans `territories` les polygones et les trous de chaque tuile (`tileIndex` = place dans `tiles`).
- **Lit**, si la clé existe, `intensityCorrection` : `tileGains`, `fieldStrength`, `isolatedTileIndices`. Elle n'est pas déclarée dans `inputs`, parce que le moteur n'a pas d'entrée facultative : la déclarer imposerait `intensity-correction` dans tout pipeline.
- **Écrit** dans `mosaic` les chemins de trois TIFF tuilés et `canvasSize` :

| Fichier | Type | Contenu |
|---|---|---|
| `mosaic_image.tif` | `CV_16UC3`, **RGB** | pixels corrigés |
| `mosaic_provenance.tif` | `CV_16UC1` | `TileClass::getId()` de la tuile d'où vient le pixel ; 0 là où le masque vaut 0 |
| `mosaic_mask.tif` | `CV_8UC1` | 255 = pixel fourni par une tuile, 0 = aucun territoire |

`getResult()` : `image` (chemin), `canvasSize`, `blockCount`, `warnings` et `rendering`, ou `error`.

`rendering` publie `openCount` (ouvertures des lecteurs de régions), `tileDecodeCount`, `stripDecodeCount`,
`cacheHitCount`, `tileVisitCount`, `peakOpenReaders`, `peakCacheBytes` (pixels décodés conservés),
`validPixelCount`, `intensityClippedPixelCount` et `intensityClippedPixelRate` (fraction sur les pixels valides).
Ces ouvertures ne comptent pas les sondes initiales, lectures de métadonnées et lectures réduites des masques.

## Paramètre

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `cacheDirectory` | string | vide | dossier de cache du projet (`core/io/work_directory.h`) : les trois TIFF vont dans `<cacheDirectory>/mosaic/`, à côté des pyramides d'`import` (`<cacheDirectory>/pyramids/`), créé si besoin. Vide : `<travail>/.cache/_default/mosaic/`. Jamais dans le dossier des images (issue #204). Il faut de la place sur ce disque : l'image seule fait environ 6 octets par pixel avant compression |

**Dossier.** Il ne dépend que de `cacheDirectory`, et non plus des tuiles : l'empreinte des trois fichiers est donc connue avant le premier `execute()`, et une reprise dans un nouveau processus saute `fusion` tant qu'ils n'ont pas changé. L'interface donne le cache du projet ; la ligne de commande, celui du script quand le script n'en donne pas.

## Fonctionnement

1. **Placement** : les coins des tuiles sont calculés par `DataNs::computeMosaicCorners` ([mosaic_corners.h](../../include/backend/core/data/mosaic_corners.h)), **la même fonction que `graphcut`** : le minimum des positions est soustrait sans être arrondi, puis chaque coin est arrondi au pixel (`cvRound`). Les territoires sont dans ce repère. La tuile la plus à gauche est en x = 0, la plus haute en y = 0, et la mosaïque mesure `max(coin + taille)` des tuiles : aucune ligne ni colonne vide sur les bords haut et gauche.
2. **Grille** : des blocs de `DataNs::BLOCK_SIZE` (512) depuis (0, 0), ligne par ligne ; ceux des bords droit et bas sont plus petits.
3. **Un bloc** : `FusionRendererClass` calcule une fois l'index des tuiles par bloc et réutilise ses lecteurs entre les blocs. Pour chaque tuile candidate,
   - le territoire est dessiné sur l'intersection, polygone par polygone (`cv::drawContours`, avec la règle de `GraphCutSeamFinderClass::verifyTiling` : un trou est vidé mais son contour appartient au territoire) ;
   - s'il touche l'intersection, la région est lue par `IONs::CachedTiffReaderClass`. Le choix source/cache suit la disposition déterminée par [TilePixelReader.md](../core/TilePixelReader.md). Elle est divisée par `tileGains[i] · exp(fieldStrength · r²)` (r² dans le repère de la tuile entière ; tuile isolée : non corrigée), puis convertie vers le profil de référence si nécessaire et copiée sous le masque. Les pixels sont déjà en RGB ; le gris est étalé sur trois canaux et l'alpha est laissé de côté ;
   - le territoire est combiné avec le masque d'œuvre local réduit, conservé par `graphcut` dans les territoires et leurs checkpoints. Un ancien checkpoint sans masque reste lisible : la fusion recalcule ce masque depuis un niveau réduit ;
   - provenance et masque sont remplis au même endroit. Si le propriétaire du territoire est hors œuvre, une voisine contenant des données fournit le pixel. Aucun mélange n'est effectué, et un trou sans territoire reste vide.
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

Le LRU conserve au maximum quatre lecteurs ouverts, avec 64 Mio de pixels décodés par lecteur : au plus 256 Mio de cache. S'ajoutent les blocs de travail, les tampons des writers et les métadonnées (index spatial et masques réduits). Les handles et les transformations ICC sont réservés au fil de rendu séquentiel.

Les TIFF tuilés sont lus dans le cache pleine résolution lorsqu'il est présent. Si l'import n'y a conservé que les niveaux réduits, le lecteur garde la source pleine résolution : les bandes compressées sont décodées puis réutilisées dans son LRU, et les bandes brutes sont lues directement par décalage sur le handle ouvert. Aucun niveau réduit n'est utilisé pour les pixels finaux. Un bloc décodé dépassant la limite du lecteur est refusé avec un message demandant un cache tuilé pleine résolution, plutôt que d'allouer sans borne.

Le nombre de niveaux et les dimensions sont vérifiés sur le handle qui fournit les pixels, y compris après éviction puis réouverture. Une publication concurrente d'un cache réduit ne peut donc pas passer pour la pleine résolution. L'ordre des bits LSB2MSB est décodé par libtiff, sans copie brute.

## Masques, couleurs et écrêtage

Le masque hors œuvre réutilise l'heuristique de corrélation : seuls les pixels nuls reliés au bord sont exclus. Un noir intérieur reste une donnée. La connexité est calculée sur la tuile réduite entière, puis le masque est projeté par voisin le plus proche dans les blocs ; il n'est pas recalculé indépendamment sur chaque bloc. Une peinture noire qui atteint le bord demeure ambiguë et la précision du bord dépend du niveau réduit.

Tous les profils ICC sont examinés. Des profils RGB différents sont convertis vers le premier profil RGB valide avec Little CMS 2, en 16 bits. Des sources grises étiquetées sont converties vers cette référence, ou vers sRGB si toutes sont grises. Des profils invalides, incompatibles avec les canaux, ou un mélange de tuiles étiquetées et non étiquetées font échouer la fusion avec une raison explicite. Si toutes sont non étiquetées, la mosaïque reste non étiquetée. Le profil de référence et la résolution physique de la première tuile sont transmis au TIFF et conservés lors d'un export TIFF recadré.

Pour une source transposée à l'import (orientations TIFF 5 à 8), les axes de résolution physique sont échangés avant écriture du raster TOPLEFT.

La correction conserve sa formule et ses couleurs par défaut : elle **divise** par le gain. Un gain inférieur à 1 ou un champ éclaircissant peut donc écrêter. Le masque d'écrêtage est calculé avant bornage, sans compter l'alpha, puis compté uniquement sur les pixels effectivement retenus dans la mosaïque. Le rapport le signale sans normalisation automatique. Ce taux décrit la correction d'intensité, pas les éventuels changements de gamut de la conversion ICC.

L'empreinte inclut une version de fusion : les anciennes mosaïques sont recalculées une fois pour appliquer ces règles.

## Limites

- Pas de fondu le long de la couture : chaque pixel vient d'une seule tuile.
- Le rééchantillonnage sous-pixel reste à coordonner avec [#321](https://github.com/KIKIRPAProjet/KIKIRPA-CPP/issues/321) : les territoires et la fusion utilisent actuellement le même placement entier. Le fondu reste suivi dans [#302](https://github.com/KIKIRPAProjet/KIKIRPA-CPP/issues/302).
- La rotation des positions est ignorée (comme `graphcut`, et `absolute-pos` donne toujours 0).
- Un checkpoint `graphcut` écrit avant le passage à `DataNs::computeMosaicCorners` (minimum arrondi vers le bas) peut avoir des territoires décalés d'un pixel par rapport aux coins actuels. Le moteur ne le détecte pas : refaire `graphcut` (`startFromStep`) pour un run commencé avant.
- Deux pipelines lancés en même temps **sur le même dossier d'images** avec le dossier par défaut écriraient au même endroit.
- `fusion` dépose un fichier vide `.fusion-cache` (`DataNs::MOSAIC_CACHE_MARKER`) dans le dossier des trois TIFF : c'est à lui, et non au nom du dossier, qu'`export` reconnaît un cache qu'il peut supprimer (`removeMosaicCache`).

## Tests

`tests/steps/test_fusion_step.cpp` (images synthétiques 16 bits, TIFF pyramidaux dans un dossier temporaire) :

- pixels, provenance et masque des deux côtés d'une couture connue, canaux en RGB ;
- positions négatives : même mosaïque après une translation commune ;
- mosaïque de 700 × 600 (2 × 2 blocs, blocs de bord) comparée pixel par pixel ;
- contour d'un trou attribué au territoire qui l'entoure ;
- division par le gain, tuile isolée non corrigée, tuiles 8 bits passées en 16 bits ;
- échecs : position manquante (aucune mosaïque publiée, aucun fichier) ; un nom de fichier libre est accepté ;
- `graphcut` utilise les mêmes coins (`processImages`), et une origine fractionnaire et négative (-12,005) ne laisse ni colonne 0 vide ni pixel de trop ;
- bout en bout `fusion` → `export` ; empreinte qui suit les fichiers produits ; chaînage accepté après `graphcut`, refusé sans ;
- le dossier ne dépend que de `cacheDirectory` : l'empreinte est connue avant `execute()`, y compris dans un nouveau processus.

`tests/brightness_equalization/test_region_correction.cpp` vérifie que corriger une tuile région par région redonne `correctTile`.

`tests/steps/test_fusion_regressions.cpp` couvre le cache de bandes/tuiles, l'éviction des lecteurs, les chemins Unicode, le remplacement hors œuvre, les noirs intérieurs, les profils ICC, l'écrêtage, les checkpoints et la résolution TIFF.
`test_fusion_benchmark` compare des sources 16 bits en bandes, grises et RGB, avec recouvrement, sur trois répétitions après chauffe. L'empreinte de tous les pixels est comparée entre répétitions ; la comparaison de révisions utilise le même banc et une instrumentation temporaire des ouvertures et décodages TIFF.
