# KIKIRPA-CPP

Logiciel d'assemblage (stitching) en C++ : il reconstruit une seule image d'une œuvre à partir de tuiles photographiées qui se recouvrent. Il est écrit en C++17, avec OpenCV, libtiff, libjpeg, ONNX Runtime, nlohmann/json et Qt 6.

Le travail est découpé en étapes (*steps*) enchaînées par un pipeline décrit en JSON :

```
import → appariement → positionnement → intensité → seamline → assemblage → export
```

**État (12/12/2026)** : toutes les étapes, de l'import à l'export, s'enchaînent en ligne de commande et depuis l'interface Qt (exécution dans un `QThread` avec pause, reprise et annulation, ouverture et reprise de projets `.projPolyptik`, corrections manuelles des appariements, export TIFF 16/8 bits et JPEG).

Un pipeline JSON se lance avec `build/<preset>/stitching --pipeline <script.json>` (ajouter `.exe` sous Windows), et se reprend après un échec avec `--resume`. Options, codes de sortie et reprise : [docs/core/Pipeline.md](docs/core/Pipeline.md#lancer-un-pipeline). Les chemins peuvent contenir des caractères non ASCII (« œuvre_été », « 作品 »). Sans argument, `stitching` ouvre l'interface graphique.

## Par où commencer

| Pour… | Lire |
|---|---|
| **comprendre le projet** : ce que fait chaque step, ses entrées et sorties, comment le lancer, ce qui reste à faire | [docs/COMPRENDRE_LE_PROJET.md](docs/COMPRENDRE_LE_PROJET.md) |
| **installer le projet sur son poste**, du poste vide à l'application lancée | [docs/DEMARRER.md](docs/DEMARRER.md) |
| les dépendances et les options du build | [docs/BUILD.md](docs/BUILD.md) |
| les choix techniques et bibliothèques | [docs/CHOIX_TECHNIQUES.md](docs/CHOIX_TECHNIQUES.md) |
| se repérer dans le code | [docs/CARTE_ARCHITECTURE.md](docs/CARTE_ARCHITECTURE.md) |
| écrire du code, ouvrir une pull request | [docs/CONVENTIONS.md](docs/CONVENTIONS.md) |
| le script JSON, la reprise et les checkpoints | [docs/core/Pipeline.md](docs/core/Pipeline.md) |
| un step ou un algorithme en détail : ses entrées, ses sorties, ses paramètres | [docs/steps/](docs/steps/), [docs/algorithms/](docs/algorithms/) |
| ajouter un step | [docs/steps/AJOUTER_UN_STEP.md](docs/steps/AJOUTER_UN_STEP.md) |

## Compiler en bref

Sous Windows, une fois les dépendances installées, une commande compile et lance l'application, depuis n'importe quel terminal :

```sh
python scripts/demarrer.py
```

Sous Linux et macOS, ou à la main :

```sh
cmake --preset <windows-aqt | linux | macos>   # sous Linux/macOS : ajouter -DONNXRUNTIME_ROOT=<dossier>
cmake --build --preset <même preset>
ctest --preset <même preset>
```

Avant cela, il faut installer les dépendances : pas à pas dans [docs/DEMARRER.md](docs/DEMARRER.md), liste complète dans [docs/BUILD.md](docs/BUILD.md).

## Organisation du dépôt

```
include/backend, src/backend   moteur (core/), steps (steps/), algorithmes (algorithms/)
include/frontend, src/frontend interface Qt
tests/                         tests unitaires GoogleTest
docs/                          documentation
cmake/                         modules CMake (dépendances, cibles, tests, installation)
resources/                     icônes, logos, crédits et ressources Qt (`resources.qrc`, `stitching.rc`)
scripts/                       `demarrer.py` (compilation/lancement Windows), `generer_icones.py` (icônes)
```
