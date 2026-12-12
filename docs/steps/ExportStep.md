# ExportStepClass

Code : [export_step.h](../../include/backend/steps/export_step.h) / [export_step.cpp](../../src/backend/steps/export_step.cpp), namespace `StepsNs`.

Dernier step du pipeline. Il **publie** l'image de la mosaïque, déjà écrite sur disque par l'assemblage, sous le nom `mosaic.tif` (ou un nom configuré) dans le dossier choisi. En TIFF, le fichier est copié tel quel. `format: "psd"` produit un PSD RGB 16 bits ; `format: "psb"` produit son équivalent grand document, conçu pour les images de plus de 2 Gio (y compris au-delà de 4 Gio). Pour ces deux formats, `splitLayers` permet de choisir entre un composite aplati et un calque par tuile. Les deux conservent le profil ICC éventuel et lisent l'image par bandes pour limiter la mémoire. En mode calques, chaque tuile ayant reçu au moins un pixel devient un calque, limité à la boîte englobante de ses pixels et transparent là où la provenance l'attribue à une autre tuile. Les couleurs viennent de la mosaïque assemblée, donc les corrections et les coutures sont conservées exactement ; le composite fusionné est aussi inclus. PSD est limité à 30 000 pixels par côté, 32 767 calques et à 2 Gio ; PSB à 300 000 pixels par côté et 32 767 calques. Si un fichier du même nom existe déjà dans le dossier de destination, il n'est pas écrasé : le nouvel export prend le numéro qui suit le plus élevé présent (` (1)`, ` (2)`...).

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `mosaic` | `Mosaic` | `DataNs::Mosaic` | `fusion` |
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Sortie | — | — | — | aucune : ce step termine le pipeline ; il écrit le format choisi (ou nom incrémenté) |

`DataNs::Mosaic` est défini dans `core/data/algorithm_types.h`. C'est une description légère : les chemins de trois TIFF tuilés (image, provenance, masque) et `canvasSize`, les dimensions de la mosaïque. L'export lit seulement :

- `imagePath` : TIFF tuilé RGB 16 bits, écrit bloc par bloc par l'assemblage avec `IONs::TiledTiffWriterClass` ([core/TiledTiffWriter.md](../core/TiledTiffWriter.md)) ;
- `canvasSize` : comparé aux dimensions lues dans l'en-tête du TIFF.

`provenancePath` et `maskPath` servent à répartir les pixels dans les calques Photoshop ; ils ne sont pas exportés comme fichiers distincts.

`getOutput()` fournit le chemin publié, les dimensions et l'indication TIFF/BigTIFF (toujours `false` pour PSD/PSB). `getResult()` contient `image` (`path`, `bigTiff`, `format`), `canvasSize` et, si `removeMosaicCache` a été demandé, `removedMosaicCacheFiles`, ou `error`.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `outputDirectory` | string | vide | dossier où publier l'image ; vide = dossier Téléchargements de l'utilisateur courant. Créé s'il n'existe pas |
| `filename` | string | `mosaic.tif` | nom du fichier de sortie. Sans extension, l'extension du format est ajoutée ; pour PSD/PSB, l'extension est normalisée en `.psd`/`.psb`. Avec `.jpg` ou `.jpeg` en format TIFF, l'image est convertie en JPEG Baseline 8 bits en streaming (sous-échantillonnée uniquement au-delà de 65 500 px). S'il existe déjà, un suffixe ` (1)`, ` (2)`... est ajouté |
| `removeMosaicCache` | bool | `false` | supprimer le cache de la mosaïque après un export réussi (voir ci-dessous ; ignoré en JPEG) |
| `format` | string | `tiff` | `tiff` (copie sans perte), `psd` ou `psb` (documents Photoshop 16 bits). Les extensions sont `.tif`, `.psd` et `.psb`. En TIFF, `.jpg`/`.jpeg` exporte un JPEG. |
| `splitLayers` | bool | `true` | En PSD/PSB, répartir les pixels dans un calque par tuile. Si `false`, écrit uniquement le composite aplati. Ignoré en TIFF. |

## Fonctionnement

1. **Contrôle** : l'en-tête de `imagePath` est lu sans décoder de pixel. Le fichier doit être un TIFF tuilé, à 3 canaux de 16 bits, aux dimensions de `canvasSize`.
2. **Nom unique** : si `<filename>` ou une de ses copies numérotées existe déjà dans le dossier de sortie, le step prend le numéro qui suit le plus élevé présent : `<nom> (1).tif`, `<nom> (2).tif`, etc. Le dernier export est ainsi toujours celui de numéro maximal, même si des copies intermédiaires ont été supprimées.
3. **Publication** : en TIFF, `IONs::copyFileReplacing` copie le fichier sous un nom temporaire dans `outputDirectory`, puis le renomme vers le chemin unique déterminé. En JPEG (`.jpg`/`.jpeg` avec `format: tiff`), l'image est lue par bandes de 512 lignes via `PyramidalTiffReaderClass`, convertie en RGB 8 bits et encodée en JPEG Baseline (qualité 85, avec profil ICC embarqué s'il est présent). En PSD/PSB, le writer écrit le composite RGB 16 bits et, si `splitLayers` est vrai, les plans RGB et l'alpha de chaque calque en big-endian dans un temporaire, puis ne publie le fichier qu'une fois complet. Une erreur ne pollue pas la destination.

En TIFF, le format du fichier (blocs de 512 × 512, Deflate avec prédicteur horizontal, TIFF ou BigTIFF selon la taille) est celui qu'a choisi le writer de l'assemblage : l'export ne le réécrit pas. Avec `splitLayers`, chaque calque contient les pixels RGB 16 bits attribués à une seule tuile, avec un canal alpha qui rend transparents les pixels attribués aux autres ; les calques sans pixel attribué sont omis. Les calques sont rognés à leur boîte englobante, mais les trous internes restent transparents. Le composite final est inclus pour l'aperçu et correspond à l'image fusionnée. Utiliser PSB dès que le document pourrait dépasser les limites PSD, en particulier pour un export de plus de 4 Gio.

**Source conservée** : la sortie de l'assemblage reste en place. On peut ainsi refaire l'export (par exemple vers un autre dossier) sans refaire l'assemblage, dont le checkpoint reste valable. En TIFF, une copie exacte est publiée ; en PSD/PSB, le fichier est réencodé.

Les fichiers annexes d'anciennes exécutions ne sont pas supprimés.

## Supprimer le cache de la mosaïque

Avec `removeMosaicCache` à `true`, les **trois** TIFF écrits par `fusion` dans `<cacheDirectory>/mosaic`
(image, provenance, masque) sont supprimés après un export réussi, et leur dossier avec eux s'il ne reste rien
dedans. Sur une grille 10 × 10, c'est **40 à 60 Gio** récupérés : en TIFF, l'image publiée est une copie exacte de
la mosaïque ; en PSD/PSB, elle est réencodée sans perte de précision, et `fusion` sait la refaire. En JPEG, ce
paramètre est ignoré afin de préserver la mosaïque 16 bits sans perte.

Deux garde-fous :

- **après** la copie, jamais avant : la mosaïque n'est jetable qu'une fois publiée ailleurs ;
- **seulement dans un vrai dossier de cache** : `fusion` dépose un fichier vide `.fusion-cache`
  (`DataNs::MOSAIC_CACHE_MARKER`) dans le dossier où il écrit. Un fichier dont le dossier n'a pas ce marqueur
  (checkpoint d'une version qui écrivait ailleurs, même dans un dossier nommé `mosaic`) n'est pas un cache : rien
  n'est supprimé et `removedMosaicCacheFiles` vaut 0. Le marqueur ne part qu'avec les trois fichiers ;
- **jamais le fichier qui vient d'être publié**. Si le dossier de sortie tombe sur le cache, la destination peut
  être l'un des trois fichiers, et `copyFileReplacing` n'a alors rien copié : le supprimer détruirait l'export.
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
- le dossier de sortie ne peut pas être créé, ou la copie, l'écriture ou le renommage échoue ;
- un PSD dépasse 30 000 pixels par côté, 32 767 calques ou la limite de taille de 2 Gio ;
- un PSB dépasse 300 000 pixels par côté ou 32 767 calques ;
- `splitLayers` est activé et la carte de provenance ou le masque est absent, invalide ou incompatible avec la liste des tuiles.

## Checkpoint

L'export n'a pas de sortie dans le DataStore. Son empreinte de reprise (`externalInputsFingerprint`) suit l'existence, la taille et la date de modification du dernier fichier publié. Après `execute()`, c'est le fichier qui vient d'être écrit ; à la reprise d'un run, avant `execute()`, le step le retrouve sur le disque (numéro maximal). Tant que ce fichier est là, inchangé, le checkpoint reste valable et la reprise ne crée pas de copie de plus ; s'il est supprimé ou modifié, l'export est refait.

L'entrée `Mosaic` a sa sérialisation dans `pipelineTypes()` (`core/checkpoint/checkpoint_types.cpp`) : seuls les chemins et les dimensions sont écrits, les pixels restent dans les TIFF.

```json
{ "imagePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_image.tif",
  "provenancePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_provenance.tif",
  "maskPath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_mask.tif",
  "canvasSize": [17400, 6810] }
```

## Mémoire

En TIFF, aucune image n'est chargée. En PSD/PSB, une bande de 16 lignes au maximum est lue à la fois ; en mode calques, une première passe calcule les boîtes englobantes, puis chaque canal est écrit en flux. La mémoire reste bornée par les bandes, indépendamment de la taille de l'image et du nombre de tuiles.

## État de l'enchaînement

`export` se place après `fusion`, qui produit `mosaic` ([FusionStep.md](FusionStep.md)) ; sans lui, `buildPipeline` refuse le script. Le test de bout en bout `fusion` → `export` est dans `tests/steps/test_fusion_step.cpp`.

## Tests

`tests/core/test_export_step.cpp` (cible `export_step_tests`) : publication TIFF par défaut, création de PSD/PSB RGB 16 bits en calques et aplatis, rejet d'un format inconnu, incrémentation automatique sans écrasement, cache et empreinte ; export JPEG Baseline 8 bits (image complète, recadrée, conservation du profil ICC et sous-échantillonnage au-delà de 65 500 px). Les images, la provenance et le masque sont synthétiques, écrits avec `TiledTiffWriterClass` dans un dossier temporaire.

```text
cmake --build --preset windows-aqt --target export_step_tests
ctest --preset windows-aqt -R ExportStepTest
```

Remplacer `windows-aqt` par `linux` ou `macos` selon le système.
