# ExportStepClass

Code : [export_step.h](../../include/backend/steps/export_step.h) / [export_step.cpp](../../src/backend/steps/export_step.cpp), namespace `StepsNs`.

Dernier step du pipeline. Il **publie** l'image de la mosaïque, déjà écrite sur disque par l'assemblage, sous le nom `mosaic.tif` (ou un nom configuré) dans le dossier choisi, en TIFF 16 bits, JPEG, PSD ou PSB (Photoshop). Par défaut (`format` = `auto`), une mosaïque de plus de 4 Gio de pixels bruts part en PSB, les autres en TIFF (issue #297). Il ne crée ni fichier JSON, ni fichier de provenance, ni masque séparé ; les pixels sont traités par blocs en TIFF et par bandes de 512 lignes en JPEG, PSD et PSB. Si un fichier du même nom existe déjà dans le dossier de destination, il n'est pas écrasé : le nouvel export prend le numéro qui suit le plus élevé présent (` (1)`, ` (2)`...).

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `mosaic` | `Mosaic` | `DataNs::Mosaic` | `fusion` |
| Entrée | `tiles` | `TileList` | `DataNs::TileList` | `import` ; lue seulement pour un PSD/PSB en calques (identifiant et nom de chaque calque) |
| Sortie | `exportedImage` | `ExportedImage` | `DataNs::ExportedImage` | fichier publié (`mosaic.tif` ou nom incrémenté) et son format, lu par `final-verification` ; vide après un échec |

`DataNs::Mosaic` est défini dans `core/data/algorithm_types.h`. C'est une description légère : les chemins de trois TIFF tuilés (image, provenance, masque) et `canvasSize`, les dimensions de la mosaïque. L'export lit seulement :

- `imagePath` : TIFF tuilé RGB 16 bits, écrit bloc par bloc par l'assemblage avec `IONs::TiledTiffWriterClass` ([core/TiledTiffWriter.md](../core/TiledTiffWriter.md)) ;
- `canvasSize` : comparé aux dimensions lues dans l'en-tête du TIFF.

`provenancePath` et `maskPath` ne sont pas exportés comme fichiers ; en PSD/PSB avec calques, ils servent à découper l'image en un calque par tuile (voir plus bas). En TIFF, le masque fournit le canal alpha si demandé.

`getOutput()` fournit le chemin publié, les dimensions et l'indication TIFF/BigTIFF (lue dans l'en-tête ; en JPEG, `canvasSize` reflète la taille éventuellement redimensionnée à ≤ 65 500 px et `bigTiff` vaut `false` ; en PSD/PSB, `bigTiff` vaut `false`). `getResult()` contient `image` (`path`, `bigTiff`, `format` : le format réellement écrit, `tiff`, `jpeg`, `psd` ou `psb`), `canvasSize`, éventuellement le chemin et la taille de l'aperçu JPEG et, si `removeMosaicCache` a été demandé, `removedMosaicCacheFiles`, ou `error`.

Dans le dialogue d'export, le TIFF 8 bits reste disponible pour la mosaïque entière ou recadrée. Les options de pyramide, d'alpha, d'aperçu et de compression configurables s'appliquent au TIFF 16 bits.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `outputDirectory` | string | vide | dossier où publier l'image ; vide = dossier Téléchargements de l'utilisateur courant. Créé s'il n'existe pas |
| `format` | string | `auto` | `auto`, `tiff` (ou `tif`), `jpeg` (ou `jpg`), `psd` ou `psb`, sans tenir compte de la casse. Une autre valeur fait échouer le step avant toute écriture. Voir « Choix du format » |
| `filename` | string | vide (`""`) | nom du fichier de sortie (vide → `mosaic` ; tout dossier est retiré via `.filename()`). Son extension suit le format écrit (voir « Choix du format »). S'il existe déjà dans le dossier, un suffixe ` (1)`, ` (2)`... est ajouté |
| `splitLayers` | bool | `true` | PSD/PSB seulement : un calque par tuile, découpé selon les coutures ; à `false`, le document n'a que l'image composite |
| `removeMosaicCache` | bool | `false` | supprimer le cache de la mosaïque après un export TIFF, PSD ou PSB réussi (voir ci-dessous ; ignoré en JPEG) |
| `pyramid` | bool | `true` | écrire des niveaux réduits en SubIFD, jusqu'à ce que le grand côté soit inférieur ou égal à 1 024 px |
| `alpha` | bool | `false` | ajouter le masque 8 bits comme canal alpha 16 bits non prémultiplié; les pixels invalides ont alpha 0 |
| `preview` | bool | `true` | créer `<nom>_preview.jpg`, avec un grand côté limité à 4 000 px; réservé au TIFF |
| `compression` | string | `deflate` | compression TIFF : `none`, `lzw`, `deflate` ou `zstd`; prédicteur horizontal utilisé quand le codec le permet |

## Choix du format

- `auto` (défaut) : l'extension du nom l'emporte si elle désigne un format (`.tif`, `.tiff`, `.jpg`, `.jpeg`, `.psd`, `.psb`) ; sinon **PSB si `largeur × hauteur × 6 octets` dépasse 4 Gio**, TIFF en dessous. La règle est exposée par `StepsNs::shouldExportAsPsb(canvasSize)` (seuil `PSB_THRESHOLD_BYTES`), que la fenêtre d'export réutilise.
- `tiff` avec un nom en `.jpg`/`.jpeg` écrit un JPEG : c'était la seule façon de demander un JPEG avant le paramètre `format`, les scripts existants continuent de marcher.
- Extension du fichier écrit : une variante du même format est gardée (`.TIFF`, `.jpeg`) ; celle d'un autre format est remplacée (`oeuvre.tif` en `psd` → `oeuvre.psd`) ; une extension inconnue reste dans le nom (`oeuvre.v2` en `psb` → `oeuvre.v2.psb`) ; sans extension, celle du format est ajoutée (`.tif`, `.jpg`, `.psd`, `.psb`).

Dans l'interface, le pipeline écrit son export dans le cache du projet avec `format` = `tiff` (`project_setup_model.cpp`) : c'est la copie que la fenêtre d'export relit, quel que soit le format choisi ensuite.

## Fonctionnement

1. **Contrôle** : l'en-tête de `imagePath` est lu sans décoder de pixel. Le fichier doit être un TIFF tuilé, à 3 canaux de 16 bits, aux dimensions de `canvasSize`.
2. **Nom unique** : si `<filename>` ou une de ses copies numérotées existe déjà dans le dossier de sortie, le step prend le numéro qui suit le plus élevé présent : `<nom> (1).tif`, `<nom> (2).tif`, etc. Le dernier export est ainsi toujours celui de numéro maximal, même si des copies intermédiaires ont été supprimées.
3. **Réécriture tuilée** : l'image et le masque facultatif sont lus par blocs de 512 px. Le niveau 0 est écrit dans un TIFF temporaire; chaque niveau suivant est réduit par 2, écrit en SubIFD et stocké temporairement comme TIFF tuilé pour alimenter le niveau d'après. Le TIFF final n'est publié qu'une fois tous les niveaux écrits. Les champs ICC, résolution, date, artiste, droits d'auteur, description, marque et modèle sont recopiés.
4. **Aperçu** : si demandé, le TIFF final est lu par blocs et converti en JPEG Baseline 8 bits (qualité 85, profil ICC conservé), limité à 4 000 px par côté.
5. **Sortie JPEG** : pour `.jpg`/`.jpeg`, la mosaïque source est lue par bandes, convertie en RGB 8 bits et encodée en JPEG Baseline via `libjpeg` (qualité 85, avec profil ICC). Le TIFF pyramidal et ses options ne s'appliquent pas à cette sortie.

Pour un PSD ou un PSB, voir la section suivante.

Le TIFF final utilise des blocs de 512 × 512 et la compression choisie. Il est écrit en BigTIFF lorsque l'estimation de taille le demande. L'export est une réécriture sans perte de la mosaïque pleine résolution, hormis le cas JPEG.

**Publication et non déplacement** : la sortie de l'assemblage reste en place. On peut ainsi refaire l'export (par exemple vers un autre dossier) sans refaire l'assemblage, dont le checkpoint reste valable. Le prix est la place sur le disque : l'image existe deux fois. Chaque TIFF exporté est réencodé par blocs pour produire la pyramide et l'alpha facultatif.

Les fichiers annexes d'anciennes exécutions ne sont pas supprimés.

## Documents Photoshop (PSD, PSB)

`IONs::writePhotoshopDocument` ([psd_writer.h](../../include/backend/core/io/psd_writer.h) / [.cpp](../../src/backend/core/io/psd_writer.cpp)) écrit un document RGB 16 bits non compressé. PSD est limité à 30 000 px de côté et à 2 Gio ; PSB (« grand format ») monte à 300 000 px et n'a pas de limite de taille utile, ses longueurs étant sur 8 octets.

- **Composite** : l'image complète, toujours présente ; c'est ce qu'affichent les logiciels qui ignorent les calques. Le profil ICC de la mosaïque est recopié dans les ressources du document.
- **Calques** (`splitLayers`) : un par tuile qui a gardé au moins un pixel, dans l'ordre de la liste `tiles`. Un pixel appartient au calque de la tuile que la carte de provenance de `fusion` lui donne, s'il est valide dans le masque. Le calque couvre la boîte englobante de ces pixels ; ailleurs dans la boîte, son alpha vaut 0. Les coutures de l'image se retrouvent ainsi entre les calques, et la superposition des calques redonne le composite. Le nom du calque est celui du fichier source de la tuile, en Unicode (bloc `luni`, sans nul compté dans la longueur, comme Photoshop) et en ASCII (nom Pascal de secours, un `_` par caractère non ASCII).
- **Identifiants** : ceux des tuiles (`TileClass::getId()`), que `fusion` écrit dans la provenance. Un identifiant de provenance absent de la liste fait échouer l'export, comme des cartes de provenance ou de masque aux dimensions différentes de l'image.
- **Écriture** : dans un fichier temporaire du dossier de sortie, puis renommé. Les longueurs de la section des calques sont réservées puis corrigées en fin d'écriture. Avant d'écrire, la taille du document est calculée et comparée à l'espace libre du disque : s'il manque de la place, rien n'est créé. Le step comme la fenêtre d'export publient sans jamais écraser (`replaceExisting = false`, `IONs::renameWithoutReplacing` : `MoveFileExW` sans remplacement sous Windows, `renameat2`/`renamex_np` ou lien physique ailleurs) : si un autre run a pris le nom entre-temps, l'export échoue avec « destination already exists » et le fichier existant reste intact.

## Supprimer le cache de la mosaïque

Avec `removeMosaicCache` à `true` lors d'un export TIFF, PSD ou PSB (ce paramètre est ignoré pour un export JPEG, 8 bits avec perte, afin de préserver la mosaïque 16 bits), les **trois** TIFF écrits par `fusion` dans `<cacheDirectory>/mosaic`
(image, provenance, masque) sont supprimés après une publication réussie, et leur dossier avec eux s'il ne reste rien
dedans. Sur une grille 10 × 10, c'est **40 à 60 Gio** récupérés pour une perte quasi nulle : l'image publiée est une
version 16 bits de la mosaïque, et `fusion` sait la refaire.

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
- `format` n'est pas un format connu (`unsupported export format '<valeur>'`) ;
- un PSD/PSB en calques est demandé sans la liste `tiles`, ou la provenance contient un identifiant qui n'y est pas ;
- un PSD dépasserait 30 000 px ou 2 Gio (le message propose PSB), ou le disque n'a pas assez de place ;
- `canvasSize` n'est pas strictement positive ;
- l'image est introuvable ou illisible ;
- ses dimensions diffèrent de `canvasSize`, ou ce n'est pas un TIFF tuilé RGB 16 bits ;
- le dossier de sortie ne peut pas être créé, ou l'écriture ou le renommage échoue.

## Checkpoint

Dans le DataStore, l'export ne publie que la description du fichier écrit (`exportedImage`, sauvegardée dans son checkpoint ; format 1, un checkpoint plus ancien est refait). Son empreinte de reprise (`externalInputsFingerprint`) suit l'existence, la taille et la date de modification du dernier fichier publié et, pour un TIFF avec aperçu, de son JPEG associé. Après `execute()`, c'est le fichier qui vient d'être écrit ; à la reprise d'un run, avant `execute()`, le step le retrouve sur le disque (numéro maximal). Avec `auto` et sans mosaïque dans le DataStore, l'extension n'est pas connue d'avance : le step cherche le dernier `.tif` et le dernier `.psb`, et garde le plus récent. Tant que ce fichier est là, inchangé, le checkpoint reste valable et la reprise ne crée pas de copie de plus ; s'il est supprimé ou modifié, l'export est refait.

L'entrée `Mosaic` a sa sérialisation dans `pipelineTypes()` (`core/checkpoint/checkpoint_types.cpp`) : seuls les chemins et les dimensions sont écrits, les pixels restent dans les TIFF.

```json
{ "imagePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_image.tif",
  "provenancePath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_provenance.tif",
  "maskPath": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/mosaic/mosaic_mask.tif",
  "canvasSize": [17400, 6810] }
```

## Fonctions libres d'export (utilisées par l'interface)

`include/backend/steps/export_step.h` expose aussi `StepsNs::shouldExportAsPsb(canvasSize)` (règle du format `auto`) et deux fonctions bloc-à-bloc sur une région du TIFF 16 bits produit par `fusion` :

- `StepsNs::exportTiffRegionToEightBitTiff(tiffPath, region, outputPath, errorMessage)` : convertit une région (ou toute l'image si `region` est vide, contenue dans l'image) bloc par bloc (`BLOCK_SIZE`) en TIFF tuilé 8 bits RGB (`/ 257.0`), en conservant le profil ICC et en refusant `outputPath == tiffPath` ;
- `StepsNs::exportTiffRegionToBaselineJpeg(tiffPath, region, outputPath, errorMessage)` : exporte une région (ou toute l'image si `region` est vide) en JPEG Baseline 8 bits via `libjpeg` avec conservation du profil ICC.

## Fenêtre d'export de l'interface

`src/frontend/export_mode.cpp` propose, dans cet ordre : TIFF 16 bits, TIFF 8 bits, JPEG, PSD, PSB. À l'ouverture, PSB est présélectionné si `shouldExportAsPsb` est vrai pour la mosaïque, avec une phrase qui le dit. Le sélecteur de fichier propose le filtre du format choisi, et choisir un fichier d'un autre format change le format. La case « Un calque par tuile » n'est active qu'en PSD/PSB ; les calques sont construits à partir des tuiles du dernier calcul (`ArtworkCanvas::resultTiles()`, mêmes identifiants que la provenance), et les cartes de provenance et de masque sont retrouvées à côté de l'image par `StepsNs::mosaicCachePaths`. Tous les exports tournent dans un fil de travail (`QtConcurrent::run`), la fenêtre étant désactivée jusqu'à la fin.

## Mémoire

La mémoire de travail est bornée à quelques blocs 512 × 512. Les niveaux intermédiaires sont stockés sur disque plutôt que de charger la mosaïque ou une pyramide complète en mémoire.

En PSD/PSB, le writer lit des bandes de 512 lignes calées sur la grille des blocs du TIFF (`IONs::CachedTiffReaderClass`) : la mémoire est proportionnelle à la **largeur** de la mosaïque (de l'ordre de `largeur × 512 × 9` octets : image, provenance et masque), plus une boîte englobante par tuile. Chaque bloc du TIFF source est décodé un nombre fixe de fois : une passe pour les boîtes englobantes, 3 pour le composite et 4 par calque, limitées à sa boîte. `PhotoshopWriteStatistics` compte ces décodages pour les tests.

## État de l'enchaînement

`export` se place après `fusion`, qui produit `mosaic` ([FusionStep.md](FusionStep.md)) ; sans lui, `buildPipeline` refuse le script. Le test de bout en bout `fusion` → `export` est dans `tests/steps/test_fusion_step.cpp`.

## Tests

`tests/core/test_export_step.cpp` (cible `export_step_tests`) : publication par défaut sous `mosaic.tif`, incrémentation automatique sans écrasement (`mosaic (1).tif`...), support d'un nom de fichier personnalisé, contenu relu identique, sortie de l'assemblage conservée ; refus d'une image aux mauvaises dimensions ou qui n'est pas RGB 16 bits ; image ou entrée manquante ; empreinte qui suit le fichier publié, y compris pour un step neuf à la reprise ; numéro qui suit le plus élevé présent ; suppression du cache de la mosaïque demandée (les fichiers et leur dossier partent, l'export reste, le compte est dans `removedMosaicCacheFiles`), et les cas où elle ne l'est pas (défaut, paramètre à faux, ou export JPEG : rien n'est supprimé et la clé est absente du résultat) ; export JPEG Baseline 8 bits (image complète, recadrée, conservation du profil ICC et sous-échantillonnage au-delà de 65 500 px) ; PSD et PSB en calques et aplatis, format en majuscules, format inconnu, calques sans `tiles`, `auto` sous le seuil et règle `shouldExportAsPsb`, `format` = `jpeg`, extension qui suit le format, suppression du cache après un PSD. Les images sont synthétiques, écrites avec `TiledTiffWriterClass` dans un dossier temporaire.

`tests/core/test_psd_writer.cpp` (cible `psd_writer_tests`) teste le writer seul, sur une image de 700 × 1100 px (bandes qui franchissent des bords de blocs) à couture oblique : chaque pixel des calques et du composite, alpha à 0 hors de la tuile dans la boîte englobante, région recadrée, profil ICC de taille impaire, noms Unicode et noms Pascal ASCII, identifiant inconnu, cartes aux mauvaises dimensions, PSD trop grand (sans fichier ni temporaire laissé), nombre de décodages borné, refus d'écraser une destination existante. Les documents sont relus par `tests/core/photoshop_test_reader.h`, un lecteur qui vérifie chaque longueur par rapport à sa section. Les PSD et PSB produits sur une vraie œuvre (Bles, 10043 × 9477 px, 4 calques) ont aussi été relus par psd-tools : composite et calques identiques au bit près aux TIFF de `fusion`, noms exacts.

```text
cmake --build --preset windows-aqt --target export_step_tests psd_writer_tests
ctest --preset windows-aqt -R "ExportStepTest|PsdWriterTest"
```

Remplacer `windows-aqt` par `linux` ou `macos` selon le système.
