# ExportStepClass

Code : [export_step.h](../../include/backend/steps/export_step.h) / [export_step.cpp](../../src/backend/steps/export_step.cpp), namespace `StepsNs`.

Dernier step du pipeline. Il **publie** la mosaïque assemblée en TIFF tuilé, avec une pyramide d'aperçus, une compression sélectionnable et un canal alpha facultatif tiré du masque. Les pixels sont lus et réécrits par blocs; chaque réduction de la pyramide est mise en cache sur disque afin que la mémoire reste bornée. Un JPEG léger peut être créé à côté. Une sortie `.jpg` ou `.jpeg` demande directement un JPEG Baseline 8 bits. Si un fichier du même nom existe déjà dans le dossier de destination, il n'est pas écrasé : le nouvel export prend le numéro qui suit le plus élevé présent (` (1)`, ` (2)`...). Le profil ICC, la résolution et les champs TIFF descriptifs utiles sont conservés.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `mosaic` | `Mosaic` | `DataNs::Mosaic` | `fusion` |
| Sortie | — | — | — | aucune : ce step termine le pipeline ; il écrit `mosaic.tif` (ou nom incrémenté) |

`DataNs::Mosaic` est défini dans `core/data/algorithm_types.h`. C'est une description légère : les chemins de trois TIFF tuilés (image, provenance, masque) et `canvasSize`, les dimensions de la mosaïque. L'export lit seulement :

- `imagePath` : TIFF tuilé RGB 16 bits, écrit bloc par bloc par l'assemblage avec `IONs::TiledTiffWriterClass` ([core/TiledTiffWriter.md](../core/TiledTiffWriter.md)) ;
- `canvasSize` : comparé aux dimensions lues dans l'en-tête du TIFF.

`provenancePath` n'est pas exporté. `maskPath` ne sert que si `alpha` est activé.

`getOutput()` fournit le chemin publié, les dimensions et l'indication TIFF/BigTIFF. `getResult()` contient `image` (`path`, `bigTiff`), `canvasSize`, éventuellement `preview` (`path`, `canvasSize`) et `removedMosaicCacheFiles`, ou `error`.

Dans le dialogue d'export, le TIFF 8 bits reste disponible pour la mosaïque entière ou recadrée. Les options de pyramide, d'alpha, d'aperçu et de compression configurables s'appliquent au TIFF 16 bits.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `outputDirectory` | string | vide | dossier où publier l'image ; vide = dossier Téléchargements de l'utilisateur courant. Créé s'il n'existe pas |
| `filename` | string | vide (`""`) | nom du fichier de sortie (vide → `mosaic.tif` ; tout dossier est retiré via `.filename()`). S'il n'a pas d'extension, `.tif` est ajouté. Avec une extension `.jpg` ou `.jpeg`, l'image est convertie en JPEG Baseline 8 bits en streaming (sous-échantillonnée uniquement au-delà de 65 500 px). S'il existe déjà dans le dossier, un suffixe ` (1)`, ` (2)`... est ajouté |
| `removeMosaicCache` | bool | `false` | supprimer le cache de la mosaïque après un export TIFF réussi (voir ci-dessous ; ignoré en JPEG) |
| `pyramid` | bool | `true` | écrire des niveaux réduits en SubIFD, jusqu'à ce que le grand côté soit inférieur ou égal à 1 024 px |
| `alpha` | bool | `false` | ajouter le masque 8 bits comme canal alpha 16 bits non prémultiplié; les pixels invalides ont alpha 0 |
| `preview` | bool | `true` | créer `<nom>_preview.jpg`, avec un grand côté limité à 4 000 px; ignoré pour une sortie JPEG |
| `compression` | string | `deflate` | compression TIFF : `none`, `lzw`, `deflate` ou `zstd`; prédicteur horizontal utilisé quand le codec le permet |

## Fonctionnement

1. **Contrôle** : l'en-tête de `imagePath` est lu sans décoder de pixel. Le fichier doit être un TIFF tuilé, à 3 canaux de 16 bits, aux dimensions de `canvasSize`.
2. **Nom unique** : si `<filename>` ou une de ses copies numérotées existe déjà dans le dossier de sortie, le step prend le numéro qui suit le plus élevé présent : `<nom> (1).tif`, `<nom> (2).tif`, etc. Le dernier export est ainsi toujours celui de numéro maximal, même si des copies intermédiaires ont été supprimées.
3. **Réécriture tuilée** : l'image et le masque facultatif sont lus par blocs de 512 px. Le niveau 0 est écrit dans un TIFF temporaire; chaque niveau suivant est réduit par 2, écrit en SubIFD et stocké temporairement comme TIFF tuilé pour alimenter le niveau d'après. Le TIFF final n'est publié qu'une fois tous les niveaux écrits. Les champs ICC, résolution, date, artiste, droits d'auteur, description, marque et modèle sont recopiés.
4. **Aperçu** : si demandé, le TIFF final est lu par blocs et converti en JPEG Baseline 8 bits (qualité 85, profil ICC conservé), limité à 4 000 px par côté.
5. **Sortie JPEG** : pour `.jpg`/`.jpeg`, la mosaïque source est lue par bandes, convertie en RGB 8 bits et encodée en JPEG Baseline via `libjpeg` (qualité 85, avec profil ICC). Le TIFF pyramidal et ses options ne s'appliquent pas à cette sortie.

Le TIFF final utilise des blocs de 512 × 512 et la compression choisie. Il est écrit en BigTIFF lorsque l'estimation de taille le demande. L'export est une réécriture sans perte de la mosaïque pleine résolution, hormis le cas JPEG.

**Publication et non déplacement** : la sortie de l'assemblage reste en place. On peut ainsi refaire l'export (par exemple vers un autre dossier) sans refaire l'assemblage, dont le checkpoint reste valable. Le prix est la place sur le disque : l'image existe deux fois. Chaque TIFF exporté est réencodé par blocs pour produire la pyramide et l'alpha facultatif.

Les fichiers annexes d'anciennes exécutions ne sont pas supprimés.

## Supprimer le cache de la mosaïque

Avec `removeMosaicCache` à `true` lors d'un export TIFF (ce paramètre est ignoré pour un export JPEG afin de préserver la mosaïque 16 bits sans perte), les **trois** TIFF écrits par `fusion` dans `<cacheDirectory>/mosaic`
(image, provenance, masque) sont supprimés après un export TIFF réussi, et leur dossier avec eux s'il ne reste rien
dedans. La pleine résolution de l'image reste sans perte; le TIFF publié contient les options demandées.

Deux garde-fous :

- **après** la publication complète, jamais avant : la mosaïque n'est jetable qu'une fois le TIFF et l'aperçu demandé écrits ;
- **seulement dans un vrai dossier de cache** : `fusion` dépose un fichier vide `.fusion-cache`
  (`DataNs::MOSAIC_CACHE_MARKER`) dans le dossier où il écrit. Un fichier dont le dossier n'a pas ce marqueur
  (checkpoint d'une version qui écrivait ailleurs, même dans un dossier nommé `mosaic`) n'est pas un cache : rien
  n'est supprimé et `removedMosaicCacheFiles` vaut 0. Le marqueur ne part qu'avec les trois fichiers ;
- **jamais le fichier qui vient d'être publié**. Si le dossier de sortie tombe sur le cache, la destination peut
  être l'un des trois fichiers : le supprimer détruirait l'export.
  La numérotation du nom rend ce cas pratiquement inatteignable aujourd'hui, mais une option `overwrite` (prévue
  par #133) le rendrait réel.

Et deux conséquences, qui expliquent le défaut à `false` :

- une **reprise** (`--resume`) refera `fusion`, dont l'empreinte porte justement sur ces trois fichiers, puis
  l'export, qui écrira une copie de plus (` (1)`). C'est cohérent, mais ce n'est pas gratuit sur une grande
  mosaïque ;
- l'aperçu de la mosaïque de l'interface n'a plus rien à lire.

Une suppression qui échoue ne fait pas échouer l'export : le compte réel est dans `removedMosaicCacheFiles`.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `result["error"]`, si :

- l'entrée `mosaic` manque ;
- `canvasSize` n'est pas strictement positive ;
- l'image est introuvable ou illisible ;
- ses dimensions diffèrent de `canvasSize`, ou ce n'est pas un TIFF tuilé RGB 16 bits ;
- le dossier de sortie ne peut pas être créé, ou l'écriture ou le renommage échoue.

## Checkpoint

L'export n'a pas de sortie dans le DataStore. Son empreinte de reprise (`externalInputsFingerprint`) suit l'existence, la taille et la date de modification du TIFF et de l'aperçu si activé. Après `execute()`, ce sont les fichiers qui viennent d'être écrits ; à la reprise d'un run, avant `execute()`, le step les retrouve sur le disque (numéro maximal). Tant que ces fichiers sont là, inchangés, le checkpoint reste valable ; si l'un est supprimé ou modifié, l'export est refait.

L'entrée `Mosaic` a sa sérialisation dans `pipelineTypes()` (`core/checkpoint/checkpoint_types.cpp`) : seuls les chemins et les dimensions sont écrits, les pixels restent dans les TIFF.

```json
{ "imagePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_image.tif",
  "provenancePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_provenance.tif",
  "maskPath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_mask.tif",
  "canvasSize": [17400, 6810] }
```

## Fonctions libres d'export (utilisées par l'interface)

`include/backend/steps/export_step.h` expose aussi deux fonctions bloc-à-bloc sur une région du TIFF 16 bits produit par `fusion` :

- `StepsNs::exportTiffRegionToEightBitTiff(tiffPath, region, outputPath, errorMessage)` : convertit une région (ou toute l'image si `region` est vide, contenue dans l'image) bloc par bloc (`BLOCK_SIZE`) en TIFF tuilé 8 bits RGB (`/ 257.0`), en conservant le profil ICC et en refusant `outputPath == tiffPath` ;
- `StepsNs::exportTiffRegionToBaselineJpeg(tiffPath, region, outputPath, errorMessage)` : exporte une région (ou toute l'image si `region` est vide) en JPEG Baseline 8 bits via `libjpeg` avec conservation du profil ICC.

## Mémoire

La mémoire de travail est bornée à quelques blocs 512 × 512. Les niveaux intermédiaires sont stockés sur disque plutôt que de charger la mosaïque ou une pyramide complète en mémoire.

## État de l'enchaînement

`export` se place après `fusion`, qui produit `mosaic` ([FusionStep.md](FusionStep.md)) ; sans lui, `buildPipeline` refuse le script. Le test de bout en bout `fusion` → `export` est dans `tests/steps/test_fusion_step.cpp`.

## Tests

`tests/core/test_export_step.cpp` (cible `export_step_tests`) : publication par défaut sous `mosaic.tif`, incrémentation automatique sans écrasement (`mosaic (1).tif`...), support d'un nom de fichier personnalisé, contenu relu identique, sortie de l'assemblage conservée ; refus d'une image aux mauvaises dimensions ou qui n'est pas RGB 16 bits ; image ou entrée manquante ; empreinte qui suit le fichier publié, y compris pour un step neuf à la reprise ; numéro qui suit le plus élevé présent ; suppression du cache de la mosaïque demandée (les fichiers et leur dossier partent, l'export reste, le compte est dans `removedMosaicCacheFiles`), et les cas où elle ne l'est pas (défaut, paramètre à faux, ou export JPEG : rien n'est supprimé et la clé est absente du résultat) ; export JPEG Baseline 8 bits (image complète, recadrée, conservation du profil ICC et sous-échantillonnage au-delà de 65 500 px). Les images sont synthétiques, écrites avec `TiledTiffWriterClass` dans un dossier temporaire.

```text
cmake --build --preset windows-aqt --target export_step_tests
ctest --preset windows-aqt -R ExportStepTest
```

Remplacer `windows-aqt` par `linux` ou `macos` selon le système.
