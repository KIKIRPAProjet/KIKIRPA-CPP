# TIFF pyramidal : écriture et lecture

Code :

- `core/io/pyramidal_tiff_writer.h` / `.cpp` : création d'un TIFF pyramidal tuilé ;
- `core/io/pyramidal_tiff_reader.h` / `.cpp` : lecture d'une région d'un niveau de la pyramide
  et récupération de métadonnées TIFF optionnelles.

Tests : `tests/core/test_pyramidal_tiff_reader.cpp`.

Pour écrire une image trop grande pour la mémoire (la mosaïque), bloc par bloc et sans pyramide : `IONs::TiledTiffWriterClass`, voir [TiledTiffWriter.md](TiledTiffWriter.md). Le reader décrit ici relit aussi ses fichiers (niveau `0`).

## Principe

Un TIFF pyramidal contient plusieurs versions de la même image :

| Niveau | Résolution                              |
| ------ | --------------------------------------- |
| `0`    | résolution originale                    |
| `1`    | moitié de la largeur et de la hauteur   |
| `2`    | quart de la largeur et de la hauteur    |
| `3`    | huitième de la largeur et de la hauteur |

Le nombre de niveaux à écrire est donné par `levelCount` (0 = `DataNs::LEVEL_COUNT`) : le cache d'import en demande
un de moins quand le niveau 0 reste dans l'image de l'œuvre, et lui passe alors la demi-résolution
([TilePixelReader.md](TilePixelReader.md)). Le nombre de niveaux d'une pyramide complète est défini par
`DataNs::LEVEL_COUNT`. Chaque niveau est stocké en tuiles
de `DataNs::BLOCK_SIZE` pixels de côté. Le writer utilise actuellement une taille de 512 × 512
pixels et une compression **Deflate avec prédicteur horizontal** (`COMPRESSION_ADOBE_DEFLATE` et
`PREDICTOR_HORIZONTAL`). Les dimensions des niveaux réduits sont calculées par division
entière : elles peuvent donc être arrondies vers le bas.

Le prédicteur remplace chaque échantillon par sa différence avec le précédent de la même ligne et
du même canal. Sur une image 16 bits, c'est lui qui fait tout le travail : sans prédicteur, le LZW
produit un fichier **19 % plus gros que les pixels bruts** (mesuré le 24/11/2026 sur une tuile de
`data/02-Philadelphia`), parce qu'il ne trouve aucune répétition d'octets à compresser. L'ordre des
`TIFFSetField` compte : `TIFFTAG_PREDICTOR` est un champ du codec, libtiff le refuse s'il arrive
avant `TIFFTAG_COMPRESSION`. À la lecture, il n'y a rien à faire : `TIFFReadEncodedTile` défait le
prédicteur et la compression. Les pyramides écrites en LZW avant ce changement restent donc
lisibles, mais elles ne sont réécrites que si leur source change : pour en profiter, supprimer
`<cacheDirectory>/pyramids`, sous le dossier de travail (`core/io/work_directory.h`), jamais dans le dossier des images.

Les niveaux réduits sont créés successivement avec `cv::INTER_AREA`. Les dimensions sont donc
arrondies vers le bas, comme dans `TileClass`.

## Formats acceptés

Le writer accepte une matrice OpenCV 2D non vide :

- profondeur `CV_8U` ou `CV_16U` ;
- 1, 3 ou 4 canaux ;
- image en mémoire continue ou non continue.

Le format est conservé dans le TIFF. Une image 16 bits reste donc 16 bits à la lecture.
Les niveaux réduits gardent également le nombre de canaux de l'image d'origine.

**Ordre des canaux.** Le writer écrit les canaux dans l'ordre reçu, et le TIFF déclare `PHOTOMETRIC_RGB` dès
qu'il y en a plusieurs : l'appelant doit donc fournir du **RGB** (RGBA à 4 canaux), et non l'ordre BGR de
`cv::imread`. C'est le cache d'import qui convertit, une fois, à l'écriture
([pyramid_cache.h](../../include/backend/core/io/pyramid_cache.h)). Avant le 24/11/2026 le fichier déclarait du
RGB en stockant du BGR, et chaque lecteur défaisait l'erreur de son côté : `fusion` par un `BGR2RGB`, l'aperçu
de l'interface par une `QImage` en `Format_BGR888` (dette T6). Les caches écrits avant cette date sont
invalidés par leur version de format et réécrits au prochain import.

## Créer un TIFF pyramidal

La fonction `IONs::createPyramidalTiledTiff` reçoit l'image source (en RGB/RGBA), le chemin de sortie,
une chaîne qui reçoit le détail de l'erreur et, en option, `PyramidalTiffOptions` (`iccProfile` et `levelCount` ≤ `DataNs::LEVEL_COUNT`) :

```cpp
#include "core/io/pyramidal_tiff_writer.h"
#include "core/io/unicode_path.h"

#include <opencv2/imgproc.hpp>

#include <string>

cv::Mat image = IONs::readImage("images/input.tif", cv::IMREAD_UNCHANGED);
if (image.channels() == 3) {
    cv::cvtColor(image, image, cv::COLOR_BGR2RGB);
} else if (image.channels() == 4) {
    cv::cvtColor(image, image, cv::COLOR_BGRA2RGBA);
}
std::string errorMessage;

const bool success = IONs::createPyramidalTiledTiff(
    image,
    "output/input_pyramid.tif",
    errorMessage
);
if (!success) {
    // errorMessage explique pourquoi l'écriture a échoué.
}
```

Le dossier parent est créé s'il n'existe pas. L'écriture passe par un fichier temporaire puis
un remplacement atomique (`IONs::replaceFile`) : en cas d'échec, le fichier temporaire est supprimé
et une destination déjà présente reste intacte. La fonction renvoie `false` si l'image est vide,
si son format ou `levelCount` n'est pas accepté, ou si une opération sur le fichier échoue.

## Lire une région

`IONs::PyramidalTiffReaderClass` est construit avec le chemin d'un TIFF pyramidal. `readRegion` reçoit (avec un 5e paramètre optionnel `int* fileLevelCount = nullptr`) :

| Paramètre      | Rôle                                                   |
| -------------- | ------------------------------------------------------ |
| `level`        | niveau à lire, avec `0` pour la résolution originale   |
| `region`       | rectangle `cv::Rect` dans les coordonnées de ce niveau |
| `output`       | matrice remplie par la fonction                        |
| `errorMessage` | détail de l'erreur si la lecture échoue                |

Exemple :

```cpp
#include "core/io/pyramidal_tiff_reader.h"

#include <opencv2/core.hpp>

#include <string>

IONs::PyramidalTiffReaderClass reader("output/input_pyramid.tif");
cv::Mat region;
std::string errorMessage;

const bool success = reader.readRegion(
    1,
    cv::Rect(100, 50, 400, 300),
    region,
    errorMessage
);
if (!success) {
    // errorMessage explique pourquoi la région n'a pas pu être lue.
}
```

Les coordonnées de `region` sont toujours exprimées dans le niveau demandé. Dans l'exemple,
`cv::Rect(100, 50, 400, 300)` désigne une région de 400 × 300 pixels du niveau `1`, et non
de la résolution originale.

La région doit avoir des coordonnées non négatives et une largeur et une hauteur strictement
positives. Elle doit être entièrement contenue dans le niveau demandé : le reader ne la
tronque pas automatiquement. En cas de succès, `output` a exactement la taille de `region`
et le type du niveau lu.

## Lire une région d'une image à bandes

Le reader ne sert pas qu'à relire le cache : depuis le 24/11/2026, il lit aussi une région d'un TIFF **à bandes**,
l'organisation habituelle des images d'acquisition. Il choisit tout seul, d'après les tags du fichier :

| Organisation | Comment la région est lue | Coût |
|---|---|---|
| tuilée | `TIFFReadEncodedTile` sur les tuiles recoupées | une tuile de 512 × 512 |
| à bandes, **non compressée**, canaux entrelacés, ordre des octets de la machine | lecture **par décalage** : l'octet d'une ligne se calcule depuis `StripOffsets` | les lignes de la région, rien de plus |
| à bandes, compressée | `TIFFReadEncodedStrip` sur les bandes recoupées | une bande entière par bande recoupée |

La lecture par décalage existe pour un cas précis : `data/02-Philadelphia` est non compressé et n'a **qu'une
seule bande de 8 700 lignes**. Par `TIFFReadEncodedStrip`, chaque région aurait coûté le décodage des 578 Mio de
l'image entière. Si le fichier ne peut pas être ouvert une seconde fois pour cette lecture, le reader retombe sur
les bandes au lieu d'échouer.

Reste un cas sans solution : une image compressée **à une seule bande**. Il n'y a rien à en tirer région par
région, et c'est à l'appelant de ne pas le tenter.

## Lecture par tuiles

Le reader n'a pas besoin de charger tout le niveau en mémoire. Il :

1. ouvre le TIFF ;
2. sélectionne le répertoire du niveau demandé ;
3. vérifie les dimensions et le format ;
4. identifie les tuiles qui croisent `region` ;
5. lit uniquement ces tuiles ;
6. copie leur partie utile dans `output` ;
7. ferme le fichier.

Chaque appel à `readRegion` ouvre et ferme le fichier. Les appels sont donc indépendants et
le reader ne conserve pas de descripteur TIFF ouvert entre deux lectures.

## Lire les métadonnées optionnelles

`readMetadata` ouvre le TIFF associé au reader et récupère, dans le répertoire principal :

- le profil ICC, copié dans `iccProfile` lorsqu'il est présent ;
- les résolutions TIFF horizontale et verticale, écrites dans `scaleX` et `scaleY`
  lorsqu'elles sont présentes.

Les métadonnées sont optionnelles. Avant la lecture, `iccProfile` est vidé et `scaleX` et
`scaleY` sont initialisées à `1.0`. L'absence de profil ICC ou de résolution ne constitue
donc pas une erreur : la fonction renvoie `true` et conserve ces valeurs par défaut.
Le profil ICC est copié dans le vecteur de sortie, qui reste indépendant des données gérées
par libtiff après la fermeture du fichier.

```cpp
#include "core/io/pyramidal_tiff_reader.h"

#include <cstdint>
#include <string>
#include <vector>

IONs::PyramidalTiffReaderClass reader("output/input_pyramid.tif");
std::vector<std::uint8_t> iccProfile;
double scaleX = 0.0;
double scaleY = 0.0;
std::string errorMessage;

const bool success = reader.readMetadata(
    iccProfile,
    scaleX,
    scaleY,
    errorMessage
);
```

Cette fonction ne valide pas le contenu de l'image et ne sélectionne pas un niveau
particulier de la pyramide. Elle renvoie `false` uniquement si le TIFF ne peut pas être
ouvert ; dans ce cas, `errorMessage` décrit l'erreur.

La classe expose aussi :
- `readLevel(level, output, errorMessage, fileLevelCount = nullptr)` : lit un niveau entier ;
- `getLevelDimensions(level, width, height, errorMessage, fileLevelCount = nullptr)` et `readPyramidDimensions(dimensions, errorMessage)` : dimensions sans décoder les pixels ;
- `getLevelCount()` : nombre de niveaux présents dans le fichier ;
- `readViewport(origin, viewportSize, zoomPercent, PyramidViewportRegion& output, errorMessage)` : lecture d'une fenêtre d'affichage au niveau adapté au zoom ;
- `readHeader(TileHeader& header, errorMessage)` : lecture rapide des tags d'en-tête (`width`, `height`, `type`, `orientation`, etc.).

## Erreurs courantes

`readRegion` renvoie `false` dans les cas suivants :

- le niveau demandé est négatif ou n'existe pas ;
- le fichier ne peut pas être ouvert ;
- la région a une taille invalide ou sort du niveau ;
- les métadonnées ou une tuile/bande ne peuvent pas être lues ;
- le format de l'image n'est pas supporté.

Dans tous ces cas, `errorMessage` contient une description en anglais, conformément aux
conventions des messages d'erreur du code.

`readMetadata` renvoie `false` si le fichier ne peut pas être ouvert. Les métadonnées
optionnelles absentes ne provoquent pas d'échec.

## Utilisation dans un pipeline

L'import crée un cache pyramidal (`TileClass::getTiff()`) qui omet le niveau 0 lorsque la source
sait déjà servir ses régions directement (`levelZeroInSource` = `true`, l'IFD 0 du cache vaut alors
le niveau 1). Un step ne doit donc **pas** ouvrir `tile.getTiff()` directement avec `PyramidalTiffReaderClass`,
sous peine de lire la demi-résolution à la place du niveau 0 ; il passe par `IONs::TilePixelReaderClass`
(ou `IONs::readTileLevel` pour un niveau entier, [TilePixelReader.md](TilePixelReader.md)) :

```cpp
const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
cv::Mat region;
std::string errorMessage;

if (!reader.readRegion(level, requestedRegion, region, errorMessage)) {
    // Le step traite l'erreur selon son contrat.
}
```

Les pixels ne sont pas stockés dans `TileClass`. Le fichier source et le cache pyramidal doivent donc rester disponibles
pendant l'exécution du pipeline et lors d'une reprise à partir d'un checkpoint.
