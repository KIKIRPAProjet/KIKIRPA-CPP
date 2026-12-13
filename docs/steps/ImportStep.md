# ImportStepClass

Code : `steps/import_step.h` / `.cpp` (namespace `StepsNs`). Écriture du TIFF : `core/io/pyramidal_tiff_writer` ([PyramidalTiff.md](../core/PyramidalTiff.md)).

Premier step de tout pipeline. Il crée la fiche de chaque tuile (`DataNs::TileClass`) : son **identifiant**, son **fichier** et sa **case** dans la grille (ligne, colonne). Il relie ensuite chaque tuile à ses voisines. Pour chaque image, il écrit aussi un TIFF pyramidal tuilé. Il ne modifie jamais les images d'origine.

**C'est le seul step qui sait d'où vient une tuile.** Tous les steps suivants n'utilisent que son identifiant (`TileClass::getId()`) ; aucun ne relit le nom des fichiers.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | — | — | — | les images, lues sur le disque |
| Sortie | `tiles` | `Tiles` | `DataNs::TileList` = `std::vector<std::shared_ptr<DataNs::TileClass>>` | tous les autres steps |

- **Lit** les images données par la liste `tiles`, ou, si elle est vide, les images du dossier `path`. Le step n'a aucune entrée dans le DataStore : c'est le premier.
- **Écrit** dans `tiles` une fiche par image, dans l'ordre ligne puis colonne. Une fiche ne contient aucun pixel : seulement l'identifiant, la case, les chemins de la source et du TIFF pyramidal, les dimensions, le type OpenCV et les voisines (voir « Ce que contient une fiche »).
- **Écrit aussi sur le disque**, hors du DataStore, un TIFF pyramidal par image : `<cacheDirectory>/pyramids/<nom>_<empreinte>_pyramid.tif` — jamais dans le dossier des photos (issue #204), où l'empreinte (8 chiffres hexadécimaux) est calculée sur le chemin complet de l'image. Le nom est donc unique même pour deux images de même nom (`a.tif` et `a.tiff`, ou deux dossiers différents dans la liste), et ne dépend pas de la case : une grille réorganisée réutilise ses pyramides. À côté, `<pyramide>.source.json` garde la provenance (`source`, `formatVersion`, `lastRead`, `observedMaximum`). Les règles sont dans `core/io/pyramid_cache.h`, partagé avec l'interface, qui prépare les mêmes fichiers en arrière-plan dès l'import des tuiles.

`getResult()` : `tiles` (nombre de tuiles créées), `placement` (d'où viennent les cases : `list`, `fileName` ou `nameOrder`), `warnings` (voir « Validation des tuiles »), `workerCount` (pyramides générées en même temps au plus ; `0` si tout vient du cache) et `removedCachedFiles` (fichiers retirés du cache par le ménage de fin), ou `error`.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `path` | string | `images/` | dossier des images (non récursif) ; les fichiers relatifs de `tiles` y sont cherchés. Le step n'y écrit **rien** |
| `cacheDirectory` | string | vide | dossier de cache du projet (`core/io/work_directory.h`) : les pyramides vont dans `<cacheDirectory>/pyramids`. L'interface y met `<Documents>/KIK-IRPA Assemblage/.cache/<projet>_<id>`, la ligne de commande celui du script (`.cache/<script>_<id>`). Vide : `<travail>/.cache/_default` |
| `tiles` | json | `[]` | **liste des tuiles** : pour chacune, son fichier et sa case (voir ci-dessous). Vide : on utilise `format` |
| `format` | string | `img_C(\d+)_R(\d+)\.tif` | utilisé seulement si `tiles` est vide : expression régulière sur le **nom complet** du fichier, insensible à la casse, **groupe 1 = colonne, groupe 2 = ligne** |
| `columns` | int | `0` | utilisé seulement si `tiles` est vide **et** qu'aucun nom ne correspond à `format` : nombre de colonnes de la grille, que les images remplissent dans l'ordre de leurs noms. `0` = non donné |
| `cacheMaxAgeDays` | int | `15` | âge maximal, en jours, des pyramides gardées dans le cache après un import réussi. `0` ou négatif : ne rien supprimer sur l'âge |
| `effectiveBitDepth` | int | `0` | profondeur utile des pixels (8, 10, 12, 14 ou 16), pour toutes les tuiles ; le champ du même nom dans `tiles` la remplace pour une tuile. `0` = inconnue |
| `maximumWorkers` | int | `0` | nombre maximal de pyramides générées en même temps. `0` = nombre de cœurs |
| `memoryBudgetMiB` | int | `0` | mémoire maximale estimée pour la génération, en Mio. `0` = la moitié de la RAM disponible. Une tuile qui dépasse un budget donné explicitement fait échouer l'import |

### Trois façons de placer les tuiles

Le nom des fichiers n'est **jamais exigé** : il sert seulement s'il donne la case.

**1. La liste `tiles` (recommandée, écrite par l'interface).** Les noms de fichiers sont libres : personne n'a à renommer ses images.

```json
{ "name": "import", "parameters": [
    { "valueType": "string", "name": "path",  "value": "D:/oeuvres/Polyptik" },
    { "valueType": "json",   "name": "tiles", "value": [
        { "file": "2_no filter f8 v30 20cm.tif", "row": 0, "column": 0 },
        { "file": "3_no filter f8 v30 20cm.tif", "row": 0, "column": 1 },
        { "file": "1_no filter f8 v30 20cm.tif", "row": 1, "column": 0 },
        { "file": "4_no filter f8 v30 20cm.tif", "row": 1, "column": 1 } ] } ] }
```

- `file` : relatif au dossier `path`, ou absolu.
- `row`, `column` : la case, à partir de 0 (ligne 0 = en haut, colonne 0 = à gauche).
- `effectiveBitDepth` *(optionnel)* : profondeur utile pour cette tuile (remplace le paramètre global).
- Pas d'`id` dans la liste : le step le calcule à partir de la case (voir « Fonctionnement »), comme avec `format`.
- L'ordre des entrées dans la liste ne compte pas.

**2. Le nom des fichiers (`tiles` vide, des noms correspondent à `format`).** Le step prend les fichiers de `path` dont le nom correspond à `format` et y lit la colonne et la ligne. Un fichier dont le nom ne correspond pas est ignoré sans message. C'est le comportement historique : les scripts existants continuent de fonctionner.

**3. L'ordre des noms (`tiles` vide, aucun nom ne correspond à `format`).** Le step prend toutes les images TIFF de `path` (`.tif` ou `.tiff`, sans tenir compte de la casse), les trie par nom et en remplit la grille ligne par ligne sur `columns` colonnes. C'est la même règle que l'interface quand les noms ne donnent pas les cases. Il faut alors donner `columns` : sans lui, la forme de la grille est inconnue et le step s'arrête en le demandant.

```json
{ "name": "import", "parameters": [
    { "valueType": "string", "name": "path",    "value": "D:/oeuvres/Polyptik" },
    { "valueType": "int",    "name": "columns", "value": 2 } ] }
```

Avec `1_….tif`, `2_….tif`, `3_….tif` et `4_….tif`, on obtient `1` et `2` sur la ligne 0, puis `3` et `4` sur la ligne 1. Le tri est celui des caractères : `10_….tif` passe avant `2_….tif`. Si l'ordre ne convient pas, on donne la liste `tiles`.

## Fonctionnement

1. Liste les images et leur case : celles de `tiles`, sinon les fichiers du dossier qui correspondent à `format`, sinon toutes les images TIFF du dossier, rangées dans l'ordre de leurs noms sur `columns` colonnes.
2. Les trie **ligne par ligne, puis colonne par colonne**. L'identifiant d'une tuile (`TileClass::getId()`) est sa place dans cet ordre : 0, 1, 2… C'est cet identifiant que les autres steps utilisent (`tileIdA`, `tileIdB`, `tileId` des positions…). Deux tuiles dans la même case font échouer le step.
3. Pour chaque image : si sa pyramide existe et que sa provenance est **identique** à l'empreinte actuelle de la source et à `formatVersion`, la réutilise sans lire l'image (dimensions, type et `observedMaximum` lus dans la pyramide/provenance). Sinon, lit l'image (les orientations TIFF transposées 5–8 sont décodées et pivotées via `PyramidalTiffReaderClass`, les autres via `IONs::readImage(..., IMREAD_UNCHANGED)` avec conversion BGR→RGB / BGRA→RGBA), extrait le profil ICC et `observedMaximum` hors alpha, sonde la source (`probeSource`, pour omettre le niveau 0 si la source sait servir ses régions), écrit la pyramide (fichier temporaire puis `IONs::replaceFile`) et sa provenance, puis libère l'image. Une source remplacée, même par un fichier plus ancien, refait donc sa pyramide. Crée ensuite la fiche avec sa case (`setGridPosition`). Plusieurs images peuvent être en mémoire à la fois, dans la limite de `maximumWorkers` et de `memoryBudgetMiB` (voir « Génération des pyramides »).
4. Relie les voisines (gauche, droite, haut, bas) d'après les cases. Une case vide de la grille donne une voisine nulle.

## Ce que contient une fiche

`TileClass` ne contient **aucun pixel** :

- `id` : l'identifiant de la tuile, utilisé par tous les steps ;
- `gridRow`, `gridColumn` : sa case dans la grille (`getGridRow()`, `getGridColumn()`) ;
- `source` : chemin de l'image d'origine ;
- `tiff` : chemin du TIFF pyramidal ;
- `type` : type OpenCV de l'image, par exemple `CV_16UC3` = 18 ;
- `observedMaximum`, `effectiveBitDepth` : dynamique des pixels (voir ci-dessous) ;
- les dimensions des 4 niveaux de la pyramide (pleine résolution, 1/2, 1/4, 1/8) ;
- les pointeurs vers les voisines.

`TileList` est un vecteur de `shared_ptr`, pour que les copies du DataStore partagent les mêmes fiches et que les pointeurs vers les voisines restent valides.

## Ce qui est écrit dans le checkpoint (`tiles.json`)

```json
[
  { "id": 0, "source": "D:/oeuvre/tuiles/2_no filter.tif", "row": 0, "column": 0,
    "tiff": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/pyramids/2_no filter_3f1c9a07_pyramid.tif",
    "width": 9000, "height": 7000, "type": 18, "left": -1, "right": 1, "top": -1, "bottom": 2,
    "observedMaximum": 4095.0, "effectiveBitDepth": 12 },
  { "id": 1, "source": "D:/oeuvre/tuiles/3_no filter.tif", "row": 0, "column": 1,
    "tiff": "C:/Users/me/Documents/KIK-IRPA Assemblage/.cache/Polyptik_3f9a2c1b/pyramids/3_no filter_8b42d5e1_pyramid.tif",
    "width": 9000, "height": 7000, "type": 18, "left": 0, "right": -1, "top": -1, "bottom": 3,
    "observedMaximum": 4012.0, "effectiveBitDepth": 12 }
]
```

Les valeurs de cet exemple sont inventées ; la forme est celle de `saveTiles` (`core/checkpoint/checkpoint_types.cpp`). `-1` = pas de voisine. À la reprise, le TIFF pyramidal doit toujours exister.

## Ce que contient le cache

Les quatre niveaux de la pyramide, **sauf** quand l'image de l'œuvre sait servir une région de sa pleine
résolution : le niveau 0 y est alors laissé, et le cache ne garde que les trois niveaux réduits. Mesuré sur
`data/02-Philadelphia` : **962 Mio au lieu de 5,4 Gio** pour six tuiles. La décision est prise image par image par
`IONs::probeSource`, et `IONs::TilePixelReaderClass` lit ensuite les pixels sans que les steps aient à le savoir
([TilePixelReader.md](../core/TilePixelReader.md)).

## Ménage du cache

À la fin d'un import réussi, le step retire du cache :

- les pyramides dont l'image source **n'existe plus** (renommée, retirée, ou cache d'un dossier déplacé) : le chemin de la source est lu dans la provenance, puisque le nom du fichier ne permet pas de le retrouver ;
- celles qui **n'ont pas servi** depuis `cacheMaxAgeDays` jours, d'après le champ `lastRead` de leur provenance, posé à chaque réemploi.

Le ménage a lieu **à la fin**, et non au début : les pyramides de ce run viennent d'être employées, donc aucune n'est périmée et il n'y a pas de liste d'exclusion à tenir. Au début, une pyramide inutilisée depuis plus de `cacheMaxAgeDays` jours aurait été supprimée puis reconstruite aussitôt. Un échec de ménage ne fait pas échouer l'import : les fonctions de `core/io/pyramid_cache.h` ne lèvent pas.

L'interface a le même ménage à la demande, par le bouton « Libérer l'espace du cache » de l'onglet Grille, qui vide tout après confirmation et reste grisé pendant un calcul.

## Empreinte et reprise

`externalInputsFingerprint()` renvoie un objet JSON versionné (`{"importMetadataVersion": 1, "files": [[nom, taille, date, aPyramide], ...]}`) pour chaque image retenue (nom ou chemin complet avec la liste `tiles`). Ajouter, retirer ou modifier une image périme le checkpoint de l'import, et tous les steps suivants sont refaits. Modifier la liste `tiles` change les paramètres du step, ce qui périme aussi le checkpoint.

Le cache compte dans l'empreinte pour que sa suppression soit **réparable** : sans ça, un cache effacé laissait le checkpoint valable, et la reprise échouait au chargement de `tiles` (« missing pyramidal TIFF »). Seule la présence du fichier est prise, jamais sa taille ni sa date : l'interface réécrit les pyramides à l'identique avec une date neuve, et le checkpoint serait périmé à chaque passage de sa tâche de fond.

Un checkpoint écrit avant l'ajout des paramètres `tiles` et `columns` est jugé périmé (ses paramètres diffèrent) : l'import et la suite sont refaits.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `error`, si :

- `path` n'est pas un dossier ;
- `tiles` n'est pas un tableau, ou une entrée n'a pas la forme `{ file, row, column }` (fichier en texte, ligne et colonne en entiers positifs) ;
- un fichier de la liste est absent, importé deux fois (même chemin canonique) ou a un `effectiveBitDepth` invalide ;
- (sans liste) `format` n'est pas une expression valide ou a moins de 2 groupes ;
- (sans liste) aucun nom ne correspond à `format` et `columns` n'est pas donné, ou le dossier ne contient aucune image TIFF ;
- `columns`, `maximumWorkers` ou `memoryBudgetMiB` est négatif, ou `row`/`column` est négatif ou vaut `INT_MAX` ;
- deux tuiles occupent la même case ;
- une image est illisible, trop petite pour la pyramide (`< 8 × 8` px), d'un format non pris en charge, ou dépasse un `memoryBudgetMiB` fixé explicitement ;
- un TIFF ne peut pas être écrit.

## Validation des tuiles

L’import valide tous les en-têtes avant de commencer la génération des
pyramides. Les coordonnées invalides, les TIFF illisibles et les formats
non pris en charge sont signalés avec le chemin du fichier.

Les tuiles dont les dimensions ou le type diffèrent de ceux de la majorité sont
remontées dans `warnings` : `{ file, reason, found, expected }`. En cas de mémoire
disponible faible, un avertissement `{ file, reason }` signale également le passage
en génération séquentielle. Ces avertissements ne sont pas des erreurs. L'interface
les affiche dans son journal.

## Dynamique des pixels

Chaque tuile conserve :

- `observedMaximum` : maximum des pixels décodés à pleine résolution,
  hors canal alpha ;
- `effectiveBitDepth` : profondeur utile explicitement déclarée,
  ou zéro lorsqu’elle est inconnue ;
- une estimation de profondeur calculable à partir du maximum observé.

Une image 16 bits sombre peut rester sous 4095 : l’estimation de 12 bits
n’est donc pas une preuve de la profondeur du capteur.

Le paramètre global `effectiveBitDepth` peut être remplacé pour une tuile
par le champ du même nom dans la liste `tiles`.

Le maximum observé est conservé dans la provenance du cache et dans les
checkpoints. Une réutilisation du cache ne rescane pas les pixels.

## Génération des pyramides

`maximumWorkers` borne la concurrence ; zéro utilise la limite matérielle.
`memoryBudgetMiB` borne la mémoire estimée ; zéro utilise la moitié de la
mémoire physique disponible, qui reste la limite même avec un budget plus grand.
Une tuile compte pour deux fois sa taille décodée, plus 64 Mio, et plus
4 octets par pixel en 8 bits (tampon RGBA du décodage).

Si une seule tuile dépasse la moitié de la mémoire disponible, les pyramides
sont générées une par une, avec un avertissement. L'import n'est refusé que si
une tuile dépasse un `memoryBudgetMiB` donné explicitement. Sans mesure de la
mémoire disponible (macOS), la génération reste séquentielle.

Les tuiles déjà en cache n'occupent pas de place dans les lots.

Les identifiants et l’ordre des tuiles restent déterministes. Les résultats
ne sont publiés qu’après la réussite de tout l’import.

## Intégration avec les algorithmes

Le helper `effectiveMaximumOf(tile)` utilise une profondeur déclarée,
ou le maximum du type de stockage lorsqu’elle est inconnue.
`intensity-correction` l'utilise pour détecter la fraction utile de dynamique.

## Tests

`tests/steps/test_import_step.cpp` : liste avec des noms libres (identifiant, fichier, case, voisines), ordre de la liste sans effet, case lue dans le nom avec `format`, images rangées dans l'ordre des noms quand aucun nom ne donne la case, priorité des noms sur cet ordre, `columns` demandé quand il manque, TIFF pyramidaux distincts pour deux images de même nom, deux tuiles dans la même case, fichier absent, entrée mal formée, empreinte qui suit les fichiers de la liste, empreinte qui suit la présence de la pyramide mais pas sa date, et ménage des orphelines à la fin du run. Le step est aussi exécuté en début de pipeline par les tests des steps qui le suivent (`tests/steps/test_sift_step.cpp`, `test_lightglue_step.cpp`, `tests/intensity_correction/test_intensity_correction.cpp`), et son enregistrement est vérifié par `tests/core/test_pipeline.cpp`.
