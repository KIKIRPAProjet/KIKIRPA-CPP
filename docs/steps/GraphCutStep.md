# GraphCutStepClass

Code : `steps/graph_cut_step.h` / `.cpp` (namespace `StepsNs`). Algorithme : `algorithms/seamline/graph_cut/` (`GraphCutNs::ImagePretreatmentClass`, `GraphCutNs::GraphCutSeamFinderClass`).

Calcule les **lignes de raccord** (seamlines) entre les tuiles déjà placées, puis en déduit le **territoire** de chaque tuile : les polygones de la mosaïque dont les pixels seront pris dans cette tuile à l'assemblage. Le step ne produit pas d'image.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Vient de / va vers |
|---|---|---|---|---|
| Entrée | `tiles` | `Tiles` | `DataNs::TileList` | `import` |
| Entrée | `positions` | `Positions` | `std::vector<DataNs::TilePositionData>` | `absolute-pos` |
| Sortie | `territories` | `Territories` | `std::vector<DataNs::TileTerritory>` | `fusion` |

- **Lit** dans `tiles` le chemin de chaque image source, relue deux à la fois puis réduite de `scale`.
- **Lit** dans `positions` la position de chaque tuile, retrouvée par l'identifiant de la tuile (`tileId` = `TileClass::getId()`). Le nom du fichier n'est pas lu. La rotation est ignorée.
- **Écrit** dans `territories` une entrée par tuile : `tileIndex` (sa place dans `tiles`), `polygons`, `holes`, en pixels entiers de la mosaïque pleine résolution, et `artworkMask` (masque réduit calculé par `DataNs::computeArtworkMask`) (voir « Ce qui est écrit dans le checkpoint »).

`getResult()` : `territories` (nombre de territoires) ou `error`. Les messages d'erreur sont en anglais et ne sont pas écrits sur la console : ils passent uniquement par `result`.

## Paramètre

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `scale` | float | 0.25 (`StepsNs::DEFAULT_GRAPH_CUT_SCALE`, depuis #150 ; 1 avant) | réduction des images avant la coupe de graphe, dans ]0, 1]. 1 = pleine résolution, le plus lent ; 0.25 = coupe calculée sur des images 4 fois plus petites : la frontière entre tuiles est placée à quelques pixels près, la mosaïque garde ses pixels d'origine |

## Fonctionnement

1. **Lecture** : chemins des images source (`TileClass::getSource()`) et positions. Les positions sont remises dans l'ordre des tuiles : chacune est associée à sa tuile par son identifiant (`tileId` = `TileClass::getId()`). Une tuile sans position fait échouer le step (`no position provided for tile <id>`).
2. **Contrôles** : au moins une tuile, autant de positions que de tuiles, `scale` dans ]0, 1].
3. **Prétraitement** (`ImagePretreatmentClass::processImages`) :
   - la position de la tuile `i` est la position `i` (même ordre que les tuiles) : **le nom des fichiers n'est pas lu**, il est libre ;
   - les coins sont **décalés puis arrondis au pixel** par `DataNs::computeMosaicCorners` ([mosaic_corners.h](../../include/backend/core/data/mosaic_corners.h)) : le minimum des positions est soustrait **sans être arrondi**, puis chaque coin est arrondi (`cvRound`). La tuile la plus à gauche est donc en x = 0 et la plus haute en y = 0 : les positions de `absolute-pos` peuvent être négatives, celles de la mosaïque ne le sont pas. `fusion` place ses pixels avec la même fonction, ce qui garantit que les territoires tombent sur les tuiles ;
   - **la rotation (`rotationRadians`) est ignorée.**
4. **Coupe de graphe** (`computeSeamline`) : la coupe de graphe d'OpenCV (`COST_COLOR`) est appliquée paire par paire, sur les images réduites de `scale`. Chaque tuile est lue et réduite une seule fois, à sa première paire, puis libérée dès qu'aucune paire suivante ne l'utilise. Elle produit une **carte de provenance**, une image 8 bits de la taille de la mosaïque en pleine résolution, où chaque pixel porte le numéro de la tuile choisie (255 = aucune). D'où la limite : **moins de 255 tuiles**.
5. **Polygones et masques** (`extractPolygons`, `attachArtworkMasks`) : les contours de chaque territoire, trous compris, sont extraits de la carte de provenance, puis chaque tuile est lue au niveau pyramidal adapté via `IONs::readTileLevel` pour calculer son `artworkMask` (`DataNs::computeArtworkMask`).

## Ce qui est écrit dans le checkpoint (`territories.json`)

```json
[
  { "tileIndex": 0,
    "polygons": [ [ [0, 0], [8650, 0], [8641, 6800], [0, 6800] ] ],
    "holes": [ [] ],
    "artworkMask": "territories_0_artwork.png" },
  { "tileIndex": 1,
    "polygons": [ [ [8651, 0], [17400, 12], [17400, 6810], [8642, 6800] ] ],
    "holes": [ [] ],
    "artworkMask": "territories_1_artwork.png" }
]
```

Les valeurs de cet exemple sont inventées ; la forme est celle de `saveTerritories` (`core/checkpoint/checkpoint_types.cpp`). Un vrai contour suit la couture pixel par pixel et compte bien plus de sommets.

- `tileIndex` : place de la tuile dans `tiles`. Comme `import` numérote les tuiles dans l'ordre de `tiles`, c'est aussi son identifiant (`TileClass::getId()`).
- `polygons[i]` : contour extérieur, en **pixels entiers de la mosaïque, pleine résolution**, dans le repère décalé de l'étape 3.
- `holes[i]` : trous du polygone `i`.
- `artworkMask` : nom du PNG écrit à côté de `territories.json` (`<clé>_<tileIndex>_artwork.png`).

Les territoires sont conçus pour former un **pavage exact** : chaque pixel couvert par au moins une tuile appartient à une seule tuile, et un pixel couvert par aucune tuile reste sans territoire (`NO_TILE`). Les tests `TerritoriesTileTheMosaicExactly` et `EveryPixelGoesToATileThatCoversIt` le contrôlent à plusieurs valeurs de `scale`.

## Mémoire

Chaque tuile est lue depuis son fichier source et réduite de `scale` **une seule fois**, à sa première paire, puis gardée tant qu'une paire à venir en a besoin et libérée après sa dernière paire. Les paires sont traitées dans l'ordre des tuiles (`i`, puis `j > i`) ; `import` triant les tuiles ligne par ligne puis colonne par colonne, il reste en mémoire environ une ligne de tuiles réduites, plus deux. Une tuile qui ne chevauche aucune autre n'est jamais lue.

## Qui utilise les territoires

`fusion` prend, pour chaque pixel de la mosaïque, la tuile dont le territoire le contient ([FusionStep.md](FusionStep.md)), avec la même règle de dessin que `verifyTiling` (le contour d'un trou appartient au territoire). Le front pourra dessiner les polygones pour montrer la vraie seamline.

## Erreurs

`execute()` renvoie `false`, avec la cause dans `error`, si :

- une entrée est illisible ;
- il n'y a aucune tuile ;
- le nombre de positions diffère du nombre de tuiles ;
- `scale` est hors de ]0, 1] ;
- une tuile n'a pas de position, le prétraitement échoue (image illisible) ou le niveau réduit pour `artworkMask` ne peut pas être lu ;
- la coupe échoue (255 tuiles ou plus, image illisible).

## Tests

`tests/seamline/test_graph_cut.cpp` couvre le step et l'algorithme. Les tuiles sont des images 16 bits synthétiques, écrites dans un dossier temporaire propre à chaque test : aucun fichier externe n'est nécessaire.

- **Contrôles du step** : aucune tuile, nombre de positions différent du nombre de tuiles, trop de tuiles (255), `scale` hors de ]0, 1].
- **Exécution** : un territoire par tuile et dans l'ordre des tuiles, écriture de `territories` dans le `DataStoreClass`, lecture de `tiles` et `positions` depuis ce même DataStore.
- **Erreurs** : fichier illisible, tuile sans position (associée par identifiant). Un nom de fichier libre est accepté.
- **Algorithme** : pavage exact et pixels attribués à une tuile qui les couvre, pour `scale` = 1, 0.5 et 0.3 ; pixels hors de toute tuile laissés à `NO_TILE` ; tuile seule ; message d'erreur qui nomme la tuile illisible et qui est effacé par un appel réussi.

`tests/core/test_pipeline.cpp` vérifie en plus que `graphcut` est refusé sans step qui produit `positions`.
