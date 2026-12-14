# FinalVerificationStepClass

Code : `steps/final_verification_step.h` / `.cpp` (namespace `StepsNs`). Nom dans le script : `final-verification`.
Algorithmes : `algorithms/verification/` (`VerificationNs::computeQualityMetrics`, `VerificationNs::compareImages`).
Types : `core/data/quality_report.h` (`DataNs::QualityReport`), `core/data/verification_report.h`.

Step facultatif, placé après `export` (dans l'interface : onglet Chaîne, Vérification « Contrôle qualité »). Il fait
deux choses, et ne modifie aucun fichier :

1. **Audit qualité** de la mosaïque assemblée (issue #333), si le DataStore contient `mosaic` ;
2. **Comparaison de métadonnées** avec une référence client, si `inputImagePath` est donné.

## Entrées et sorties

| Sens | Clé | Type JSON | Type C++ | Rôle |
|---|---|---|---|---|
| Lue si présente | `mosaic` | `Mosaic` | `DataNs::Mosaic` | Les trois TIFF de `fusion` (image, provenance, masque) |
| Lue si présente | `tiles`, `positions`, `matches`, `pairResiduals` | | | Positionnement : paires reliées, résidus, emplacement des tuiles |
| Lue si présente | `exportedImage` | `ExportedImage` | `DataNs::ExportedImage` | Fichier publié par `export`, comparé à la référence |
| Sortie | `verificationReport` | `VerificationReport` | `DataNs::VerificationReport` | `details` (JSON) et `quality` (rapport et vignette) |

Ces entrées ne sont pas déclarées : le step reste utilisable seul, avec ses deux paramètres, comme avant l'audit.
`getResult()` expose `details` ; en cas d'échec, `getResult()` vaut `{"status": "failed", "error": "<message>"}`.

## Paramètres

| Nom | Type | Défaut | Rôle |
|---|---|---|---|
| `inputImagePath` | string | vide | Image de référence du client, TIFF ou JPEG. Vide : pas de comparaison |
| `outputImagePath` | string | vide | Fichier comparé à la référence. Vide : celui que l'export a publié (`exportedImage`) |

## Audit qualité

Lecture de `mosaic_image.tif`, `mosaic_mask.tif` et `mosaic_provenance.tif` par blocs de `BLOCK_SIZE`, avec
4 px de marge (3 px de bande et 1 px pour le Sobel) : le résultat ne dépend pas de la place d'une couture dans la
grille des blocs. Seuils dans `VerificationNs::QualityThresholds` (valeurs initiales, à calibrer avec le KIK-IRPA).

| Critère | Mesure | Verdict |
|---|---|---|
| Couverture | Zones invalides du masque, en pleine résolution, reliées d'un bloc à l'autre. Celles qui touchent le bord du canevas sont hors de l'œuvre ; les autres sont des trous. Couverture = valides / (valides + trous). Une zone terminée (absente de la dernière ligne d'une rangée de blocs) est comptée puis oubliée : la mémoire suit une rangée de blocs, pas le nombre de zones | Échec : un trou d'au moins `minHolePixels` (100) ; à vérifier : couverture < 99 % |
| Positionnement | Résidus médian et maximum de `pairResiduals` ; paires voisines non reliées ; tuiles isolées, situées sur la mosaïque. Sans résidus, mesuré seulement pour une tuile unique connue (`tiles`) | Échec : résidu > 5 px ou tuile isolée ; à vérifier : résidu > 2 px ou paire non reliée |
| Coutures | Transitions d'identifiant dans la provenance, hors des 2 % extérieurs. Par tronçon (couture dans une case de la grille des blocs ; un tronçon trop court rejoint le tronçon voisin qui le prolonge) : luminance et gradient moyens sur 3 px de chaque côté | À vérifier : écart de luminance > 0,08 ou de gradient > 0,10 |
| Saturation | Pixels valides dont un canal vaut 0 ou le maximum | À vérifier : plus de 1 % |

Un critère que les fichiers ne permettent pas de mesurer vaut « à vérifier » (`measured: false`), sans faire
échouer le step : c'est le cas quand `export` a supprimé le cache de la fusion (`removeMosaicCache`). Les coutures
demandent aussi le masque : la provenance vaut 0 à la fois pour le vide et pour la tuile 0 ; sans masque, elle n'est
pas ouverte. Un fichier d'un autre type que celui de fusion (image 8 ou 16 bits, masque `CV_8UC1`, provenance
`CV_16UC1`) fait échouer le step, en le nommant. Le verdict global est le
pire des quatre. La vignette (1024 px de côté au plus) marque les trous en rouge et les coutures en orange.

## Rapport de comparaison

- Dimensions brutes et affichées (`dimensions.displayed`, après rotation/transposition pour les orientations TIFF/EXIF 5 à 8), écarts signés (sortie moins référence) et rapports largeur/hauteur.
- Métadonnées techniques lues (profondeur par échantillon, nombre d'échantillons, format d'échantillon,
  interprétation photométrique, compression, orientation, configuration planaire, échantillons supplémentaires, tags texte TIFF/EXIF, informations de frame/JFIF/APP JPEG) et comparaison explicite dans `metadataComparisons` des 11 propriétés communes (`width`, `height`, `bitsPerSample`, `samplesPerPixel`, `orientation`, `make`, `model`, `software`, `dateTime`, `artist`, `copyright`).
- Présence et taille en octets (`inputBytes`, `outputBytes`) du profil ICC, égalité exacte de ses octets et état de l'équivalence colorimétrique.

Si les profils ICC sont identiques octet par octet, le rapport l'indique. S'ils diffèrent, le rapport ne conclut pas
qu'ils produisent un rendu différent : en l'absence de moteur de gestion des couleurs, leur équivalence
colorimétrique est indiquée comme indéterminée. Un profil absent est signalé comme avertissement.

Les DPI/PPI sont volontairement ignorés. Les dimensions différentes sont rapportées, mais elles ne déclenchent
aucun verdict de qualité ou de conformité.

## Exemple de rapport

```json
{
  "status": "report_ready",
  "inputImage": { "path": "ref.tif", "format": "TIFF", "metadata": { "...": "..." } },
  "outputImage": { "path": "mosaic.tif", "format": "TIFF", "metadata": { "...": "..." } },
  "dimensions": {
    "input": { "width": 1000, "height": 800 },
    "output": { "width": 1200, "height": 800 },
    "difference": { "width": 200, "height": 0 },
    "outputToInputRatio": { "width": 1.2, "height": 1.0, "aspectRatio": 1.2 },
    "displayed": { "...": "..." }
  },
  "metadataComparisons": { "width": { "equal": false, "input": 1000, "output": 1200 }, "...": "..." },
  "differences": [ "..." ],
  "warnings": [ "..." ],
  "iccProfile": {
    "inputPresent": true,
    "outputPresent": true,
    "inputBytes": 3144,
    "outputBytes": 3144,
    "identicalBytes": false,
    "colorimetricEquivalence": "colorimetric_equivalence_undetermined"
  }
}
```

`details.metadataComparison` dit si la comparaison a été faite (`done`, avec `comparedImagePath`), non demandée
(`not_requested`) ou sautée (`skipped`, avec la raison : pas de fichier exporté, ou un JPEG, PSD ou PSB : `compareImages`
ne lit qu'une sortie TIFF). Sans mosaïque, une comparaison impossible fait échouer le step. `details.status` vaut `report_ready`
après un succès ; l'audit est dans `details.quality` (`status`, `overallVerdict`, `coverage`, `positioning`, `seams`,
`saturation`).

Le step ne tente pas de décoder des tags propriétaires arbitraires. Le rapport est sauvegardé dans les checkpoints
sous `verificationReport.json` (`details` et `quality`) et `verificationReport_thumbnail.png`, au format 1
(`checkpointFormatVersion`) : un checkpoint antérieur à l'audit est refait. `externalInputsFingerprint()`
suit l'existence, la taille et la date de modification de `inputImagePath` et `outputImagePath`, sans dépendre du
DataStore : la mosaïque et le fichier exporté sont suivis par les checkpoints de `fusion` et `export`.

## Tests

`tests/steps/test_final_verification_step.cpp` couvre les différences de dimensions et de métadonnées TIFF,
les profils ICC identiques au niveau octet, les JPEG, la publication au DataStore, les erreurs de lecture, le choix
du fichier comparé, l'empreinte et le checkpoint de l'audit. `tests/steps/test_quality_metrics.cpp` couvre l'audit :
un trou et une couture décalée de 20 % d'intensité signalés (y compris sur la grille des blocs), le vide relié au
bord, la saturation, les fichiers absents, le positionnement et la forme JSON.
