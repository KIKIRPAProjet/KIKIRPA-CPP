# Choix techniques

Ce document explique les principaux choix techniques de KIKIRPA-CPP et leur
rôle dans le projet.

## Langage : C++17

Le C++ convient au traitement d'images de grande taille : il donne un contrôle
fin sur les ressources et les performances, tout en permettant de structurer
le programme en classes et composants réutilisables. Il s'intègre directement
aux bibliothèques de vision par ordinateur et à l'interface Qt utilisées ici.
La norme C++17 fournit des fonctionnalités modernes sans imposer un
environnement de compilation trop récent. Elle est définie par les cibles
CMake du backend et du frontend.

## Bibliothèques



### OpenCV 4

OpenCV 4 est utilisé pour le traitement d'image et le calcul matriciel (`core`, `imgproc`, `imgcodecs`, `stitching`, `dnn`), ce qui évite de réimplémenter des briques complexes et éprouvées :

- **`core` / `imgproc` / `imgcodecs`** : fournit `cv::Mat` (gestion RAII, vues ROI sans copie, support natif 16 bits), la FFT (`cv::dft`), la résolution par Cholesky et SVD (`cv::solve`), la détection et l'appariement (`SIFT`, `BFMatcher`, `matchTemplate`), ainsi que le traitement d'image (`cvtColor`, `resize`, `CLAHE`, `floodFill`, `findContours`). Les TIFF pyramidaux restent gérés par `libtiff`.
- **`stitching`** : fournit `GraphCutSeamFinder` pour le calcul des coutures par coupe de graphe.
- **`dnn`** : utilisé uniquement pour préparer les tenseurs d'entrée de LightGlue (`cv::dnn::blobFromImage`), tandis que l'inférence du modèle est confiée à **ONNX Runtime 1.20.1**.

OpenCV 4 a été choisie car c'est une bibliothèque qui a déjà prouvé son efficacité dans le traitement d'image, ce qui nous permet de ne pas avoir à réimplémenter des algorithmes qui ont déjà été optimisés par le passé.

### Qt 6 (Widgets, Concurrent, Gui et plugin imageformats)

Qt 6 est utilisé uniquement dans la bibliothèque `kikirpa_frontend` (`cmake/frontend.cmake`) pour l'interface graphique de bureau. CMake exige trois modules (`Widgets`, `Concurrent`, `Gui`) ainsi que le plugin `qtimageformats` (`qtiff`), vérifié explicitement à la configuration dans `cmake/dependencies_manager.cmake`.

- **`Qt6::Widgets`** : fournit tous les composants de l'interface (fenêtre principale, page d'accueil, grille de tuiles, onglets, boîtes de dialogue, canevas de prévisualisation).
- **`Qt6::Gui` et plugin `qtimageformats`** : utilisés via `QImageReader` (avec `setAllocationLimit(0)` dans `src/main.cpp`) pour charger les miniatures, les images de référence et lire des fichiers TIFF côté interface.
- **`Qt6::Concurrent` et `QThread`** : servent à ne pas bloquer l'interface pendant les opérations longues. Le pipeline tourne dans un `QThread` dédié (`PipelineRunnerClass` / `PipelineWorkerClass`), tandis que les aperçus du canevas et tous les exports côté UI (TIFF, JPEG, PSD, PSB) passent par `QtConcurrent::run` et `QFutureWatcher`.

Qt 6 permet de développer une application de bureau native en C++17 directement liée au backend, compatible Windows, Linux et macOS avec un seul code source et des outils intégrés pour le multithreading (`QThread`, signaux/slots, `QtConcurrent`).

**Alternatives écartées :**

- **GTK / wxWidgets** : intégration moins fluide sous Windows et macOS (notamment pour les vues interactives, les thèmes et le multithreading).
- **Dear ImGui** : adapté aux outils techniques légers, mais moins adapté à une application métier complète (gestion de fichiers, formulaires, dialogues natifs, accessibilité).
- **Interface web (Electron / Tauri)** : ajouterait une seconde pile technique (JavaScript/TypeScript + pont IPC) et alourdirait la distribution ainsi que le transfert d'aperçus d'images volumineuses.

### libtiff

`libtiff` gère toute la lecture et l'écriture des fichiers TIFF volumineux dans `core/io/` et dans le step `export`.

- **TIFF pyramidaux et lecture partielle** : `PyramidalTiffWriterClass` génère des pyramides multi-résolution (niveaux `1`, `1/2`, `1/4`, `1/8`) découpées en tuiles de `512 × 512` pixels, et `PyramidalTiffReaderClass::readRegion` permet de lire uniquement un rectangle donné à un niveau donné sans charger toute l'image.
- **Écriture bloc par bloc et BigTIFF** : `TiledTiffWriterClass` écrit la mosaïque finale bloc par bloc (`512 × 512`) avec une mémoire constante, et bascule automatiquement en **BigTIFF** (`"w8"`) dès que la taille estimée risque de dépasser la limite des 4 Gio du TIFF classique.
- **Compression, métadonnées et portabilité** : compression sans perte Deflate avec prédicteur horizontal (`COMPRESSION_ADOBE_DEFLATE` + `PREDICTOR_HORIZONTAL`, nettement plus efficace que LZW sur du 16 bits), préservation du profil couleur ICC (`TIFFTAG_ICCPROFILE`), et prise en charge des chemins Unicode sous Windows via `TIFFOpenW` (`core/io/unicode_path.cpp`).

Les tuiles 16 bits et la mosaïque finale peuvent dépasser plusieurs gigaoctets. `libtiff` est la bibliothèque de référence pour manipuler directement les tuiles internes d'un TIFF, le BigTIFF et les tags ICC sans charger toute l'image en mémoire.

**Alternatives écartées :**

- **`cv::imread` / `cv::imwrite` (OpenCV)** : charge ou écrit l'image complète en RAM, sans accès par région sur des TIFF pyramidaux ni contrôle direct du tuilage, du BigTIFF ou des profils ICC.
- **`QImageReader` / `QImageWriter` (Qt)** : interdit côté backend et inadapté à l'écriture bloc par bloc de mosaïques de plusieurs gigaoctets en 16 bits.

### libjpeg

`libjpeg` est utilisée dans `src/backend/steps/export_step.cpp` (`<jpeglib.h>`) pour exporter la mosaïque finale au format JPEG.

- **Écriture en streaming** : l'image est lue par blocs depuis le TIFF tuilé (`PyramidalTiffReaderClass::readRegion`), convertie de 16 bits vers 8 bits (`÷ 257`) puis encodée ligne par ligne avec `jpeg_write_scanlines`, sans jamais charger toute la mosaïque en RAM.
- **Gestion du format et des couleurs** : encodage baseline à qualité `85`, redimensionnement automatique (`cv::INTER_AREA`) si un côté dépasse `65 500` pixels, et conservation du profil ICC d'origine (`jpeg_write_icc_profile`).
- **Sécurité C/C++** : le compresseur est encapsulé en RAII (`JpegCompressor`) et les appels susceptibles de déclencher un `longjmp` sont isolés sous `setjmp`.

Sur de grandes œuvres, la mosaïque complète ne tient pas en mémoire. `libjpeg` permet d'écrire le JPEG bande par bande avec une empreinte mémoire bornée tout en gardant le profil ICC.

**Alternatives écartées :**

- **`cv::imwrite` (OpenCV)** : oblige à garder toute l'image dans un `cv::Mat` en mémoire avant d'écrire le fichier, et ne permet pas d'injecter directement le profil ICC.
- **`QImage::save` (Qt)** : imposerait une dépendance du backend envers Qt et chargerait aussi l'image entière en RAM.
- **`stb_image_write`** : simple à intégrer, mais ne gère ni l'encodage en streaming par scanlines ni l'écriture native du profil ICC.

### ONNX Runtime 1.20.1

ONNX Runtime est utilisé par le backend pour exécuter l'inférence du step d'appariement `lightglue`.

- **Pourquoi ONNX plutôt que LibTorch / PyTorch** : Les algorithmes d'apprentissage profond pour l'extraction et l'appariement de points clés (LightGlue, ALIKED, SuperPoint, DISK) sont conçus sous PyTorch en Python. L'intégration de PyTorch C++ (LibTorch) aurait imposé une dépendance de plusieurs gigaoctets, complexe à compiler et à distribuer. ONNX permet d'exporter ces modèles sous un format standardisé et de les exécuter via un runtime C++ léger, autonome et multiplateforme.
- **Modèle utilisé** : Le pipeline utilise des exports bout-en-bout issus de [fabio-sim/LightGlue-ONNX](https://github.com/fabio-sim/LightGlue-ONNX), combinant l'extracteur de descripteurs et le réseau d'appariement LightGlue - ce qui nous permet de ne pas devoir nous occuper de "donner" les points-clés à LightGlue. Le modèle de référence validé est `raco_aliked_lightglue_pipeline_k1024.onnx` (extracteur ALIKED avec 1024 points clés). Le code supporte également les formats d'export par paires pour SuperPoint et DISK (SuperPoint se débrouillait très bien pendant la phase de test).
- **Intégration et portabilité** : sous Windows, ONNX Runtime est récupéré automatiquement par CMake via le paquet NuGet officiel `Microsoft.ML.OnnxRuntime` 1.20.1 ; sous Linux et macOS, le chemin d'une installation locale est fourni via `-DONNXRUNTIME_ROOT=<dossier>`. L'inférence est parallélisée sur CPU en limitant l'utilisation des cœurs pour préserver la réactivité du système, avec support optionnel de l'accélération matérielle CoreML sous macOS (désactivée pour les modèles `raco_aliked` incompatibles).

### nlohmann/json

nlohmann/json (version 3, `cmake/dependencies_manager.cmake`) est utilisé par le backend pour tout ce qui est au format JSON :

- **Script du pipeline** : lecture et écriture de la configuration (liste des steps, paramètres, entrées et sorties). Les structures C++ sont converties automatiquement avec `NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE` (`StepConfig`, `PipelineConfig` dans `core/config/pipeline_config.h`).
- **État du run et reprise** : `RunState` (`run.json`), dont le statut est converti par `NLOHMANN_JSON_SERIALIZE_ENUM`.
- **Checkpoints** : le `manifest.json` de chaque étape et la sérialisation des sorties des steps (`Tiles`, `PairMatches`, `Positions`, etc.).
- **Résultats des steps** : `getResult()` renvoie un objet JSON (compteurs, verdicts, messages d'erreur), lu par l'interface et écrit dans le journal.

**Pourquoi nlohmann/json :**

- **Syntaxe proche du C++ standard** : un objet JSON se manipule comme une `std::map` ou un `std::vector` (`json["clé"]`, `json.at(i)`, boucles `for`), ce qui rend le code lisible par toute l'équipe sans apprendre une API particulière.
- **Conversion automatique des structures** : une macro suffit pour lire et écrire une structure C++, sans code de copie champ par champ. C'est important pour le pipeline, où chaque step a ses propres paramètres et sorties.
- **Header-only et facile à intégrer** : pas de compilation séparée. CMake utilise l'installation du système si elle existe, sinon il télécharge la version 3.11.3 automatiquement.
- **Indépendant de Qt** : le backend ne dépend pas de l'interface (voir « Architecture frontend / backend »). `QJsonDocument` de Qt aurait obligé le backend à dépendre de Qt.

**Alternatives écartées :**

- **QJson (Qt)** : rendait le backend dépendant de Qt.
- **RapidJSON** : plus rapide, mais API plus bas niveau et plus verbeuse. La vitesse n'est pas un critère ici, car les fichiers JSON du projet sont petits (scripts, états, manifestes) ; le temps de calcul est dans le traitement d'image.
- **Boost.JSON** : aurait ajouté Boost comme dépendance, lourde pour un seul usage.

### GoogleTest

GoogleTest est utilisé pour la mise en place et l'exécution des tests unitaires du projet. Il permet de vérifier automatiquement le bon fonctionnement des différentes fonctionnalités développées, de détecter les régressions et de fiabiliser les évolutions du code, sans avoir à développer un système de test spécifique :

- **`gtest`** : fournit les mécanismes nécessaires à l'écriture des tests unitaires, notamment les assertions (`EXPECT_EQ`, `ASSERT_TRUE`, `EXPECT_NEAR`, etc.), les tests indépendants (`TEST`) et les tests avec initialisation commune (`TEST_F`).
- **Exécution et rapports** : permet de regrouper les tests en suites, de les exécuter automatiquement et d'obtenir des résultats détaillés en cas d'échec, facilitant ainsi l'identification des problèmes.

GoogleTest a été choisi car il s'agit d'un framework de test largement utilisé dans l'écosystème C++, offrant une syntaxe claire, des mécanismes d'assertion complets et une intégration simple avec les systèmes de compilation et d'intégration continue. Il permet ainsi de garantir plus facilement la fiabilité du code et de limiter l'apparition de régressions lors des développements. Il est ce que pytest est à Python ou vitest à Node.js


## Architecture frontend / backend

Le code est divisé en deux bibliothèques :

- **`kikirpa_frontend`** regroupe l'interface utilisateur Qt ;
- **`kikirpa_backend`** regroupe le traitement, les données et les algorithmes,
  sans dépendre de l'interface graphique.

Cette séparation permet de faire évoluer et de tester les traitements sans
lancer l'interface, et de travailler sur les deux parties avec moins de
couplage. L'exécutable principal assemble ces bibliothèques.

Le pipeline constitue le contrat d'exécution du backend. Sa configuration
décrit en JSON une liste ordonnée d'étapes (*steps*) et leurs paramètres.
Chaque étape déclare ses entrées et sorties typées ; le pipeline vérifie avant
l'exécution que les étapes existent, que les paramètres sont valides et que
les données nécessaires sont produites en amont. Les résultats passent par un
`DataStore`, plutôt que d'être transmis directement d'une étape à l'autre.

### Steps : un traitement modulaire

Un *step* est une unité de traitement autonome du backend, par exemple
l'import des images, leur appariement ou le calcul de leur position. Il
déclare un nom, des paramètres (avec des valeurs par défaut), les données
qu'il attend et celles qu'il produit. Il lit ses entrées dans le `DataStore`,
effectue son traitement, puis y publie ses sorties. Il ne dépend donc pas
directement de l'interface ni de l'implémentation interne des steps voisins :
le contrat entre eux est constitué des clés et types des données échangées.

Cette organisation vise la modularité et le travail en équipe. Les personnes
peuvent développer des étapes différentes en parallèle, à condition de se
mettre d'accord sur les types et les clés partagés, sans devoir modifier un
traitement monolithique ni coordonner chaque détail d'implémentation. Une étape
peut être testée seule, réutilisée dans plusieurs pipelines ou remplacée par
une autre implémentation qui respecte le même contrat. Par exemple, plusieurs
steps d'appariement peuvent produire le même type `PairMatches` ; le pipeline
peut alors choisir l'algorithme sans changer les étapes qui consomment ces
résultats.

Pour garder cette indépendance, un step se limite à l'orchestration de ses
entrées, paramètres, erreurs et sorties. Un calcul substantiel est placé dans
un algorithme distinct, qui ne connaît ni le JSON ni le `DataStore` et peut
être testé indépendamment. Cette séparation rend les tests plus faciles à
écrire, à lancer et à diagnostiquer individuellement : on peut vérifier
l'algorithme ou le comportement d'un step sans exécuter tout le pipeline ni
préparer l'interface. Les tests de step vérifient son contrat et son
comportement ; la validation du pipeline vérifie que les steps assemblés sont
compatibles. Une fiche et des tests accompagnent chaque nouvelle étape.
La procédure complète est décrite dans [Ajouter un step](steps/AJOUTER_UN_STEP.md)
et les conventions dans [CONVENTIONS.md](CONVENTIONS.md).

Le format JSON est lisible et facile à générer ou à archiver. Il rend la
configuration explicite et permet de conserver le script associé à une
exécution. Les checkpoints optionnels sauvegardent les sorties sérialisables
après chaque étape : une reprise peut réutiliser les résultats valides et
recalculer l'étape dont les paramètres ou les entrées externes ont changé.
Les images sources elles-mêmes ne sont pas copiées dans ces checkpoints ; les
fichiers TIFF restent nécessaires.

L'objectif est qu'un utilisateur puisse rouvrir dans l'interface le script
JSON d'une exécution terminée, modifier sa configuration et choisir l'étape à
partir de laquelle reprendre. Le pipeline réutilise alors les checkpoints
valides des étapes précédentes et recalcule l'étape choisie ainsi que celles
qui la suivent, sans refaire inutilement tout le traitement. Si une étape
modifiée ou une entrée externe rend un checkpoint invalide, cette étape et
toutes les suivantes sont recalculées pour éviter de mélanger des résultats
incohérents. Le script conserve l'état d'exécution et les étapes terminées ;
le répertoire de checkpoints conserve leurs sorties réutilisables.

Le backend et l'interface prennent en charge la reprise (`startFromStep`,
`skipCompletedSteps` et checkpoints) : il est possible de rouvrir un projet
`.projPolyptik`, d'inspecter les checkpoints valides et de relancer le pipeline à
partir d'une étape choisie (« Relancer à partir d'ici »). La fenêtre de
confirmation de la relance permet de changer les options des étapes recalculées,
étape de départ comprise (méthode d'appariement et seuil LightGlue, égalisation,
couture, vérification…) ; celles des étapes réutilisées restent figées, car le
backend refuse un checkpoint dont les paramètres ont changé. Les images sources et
autres fichiers externes nécessaires doivent rester accessibles. Les détails du
format, de la validation et des checkpoints sont décrits dans [Pipeline](core/Pipeline.md).

## Construction et portabilité

CMake configure le projet et organise ses cibles ; les presets fournissent
des configurations communes pour Windows, Linux et macOS. Cette approche
centralise la découverte des dépendances et permet d'utiliser les mêmes
commandes de compilation et de test sur les plateformes prises en charge.
Les presets Windows et Linux utilisent Ninja ; celui de macOS utilise
Unix Makefiles.

Les dépendances sont recherchées sur le système lorsque c'est pertinent.
CMake peut récupérer automatiquement certaines dépendances fixées à une
version, notamment ONNX Runtime et, si nécessaire, nlohmann/json. Cela
simplifie la mise en place tout en limitant les différences de version ; la
première configuration nécessite une connexion Internet pour les dépendances
téléchargées. Les instructions détaillées figurent dans [BUILD.md](BUILD.md).
