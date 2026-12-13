# Compiler KIKIRPA-CPP

Première installation sur un poste, pas à pas, avec les problèmes courants : [DEMARRER.md](DEMARRER.md). Cette page est la référence : dépendances, presets et options du build.

## Dépendances

| Dépendance | Obligatoire | Rôle |
|---|---|---|
| CMake ≥ 3.21 (presets) et Ninja | oui | build |
| Compilateur C++17 | oui | MSVC 2022 sous Windows, GCC ou Clang sous Linux |
| OpenCV 4, avec le module `dnn` | oui | images, algorithmes ; OpenCV 5 n'est pas pris en charge |
| libtiff | oui | TIFF tuilés pyramidaux (`core/io/pyramidal_tiff_writer`) |
| libjpeg | oui | export JPEG en streaming (`steps/export_step`) |
| nlohmann_json 3 | oui | téléchargé automatiquement (`FetchContent`) s'il n'est pas installé |
| ONNX Runtime 1.20.1 | oui | LightGlue ; NuGet sous Windows, `-DONNXRUNTIME_ROOT` requis sous Linux/macOS |
| Qt 6 (Widgets, Concurrent, Gui, plugin imageformats) | oui | GUI (`kikirpa_frontend`) et lecture des TIFF |
| GoogleTest | oui, sauf avec `-DBUILD_TESTING=OFF` | tests unitaires (`ctest`) |
| Clang et clang-tidy | non | vérifications statiques des sources C++ (`ENABLE_CLANG_TIDY=ON`) |

## Windows (MSVC)

Les binaires officiels d'OpenCV pour Windows ne se lient **qu'avec MSVC**, pas avec MinGW.

1. **Visual Studio 2022** (Community ou Build Tools), avec la charge de travail « Développement Desktop en C++ ».
2. **OpenCV 4** : télécharger les binaires officiels pour Windows depuis [opencv.org](https://opencv.org/releases/) et extraire l'archive dans `C:\`. Le dossier de configuration doit être `C:\opencv\build`.
3. **libtiff et GoogleTest via vcpkg** (pas Qt) :
   ```bat
   git clone https://github.com/microsoft/vcpkg C:\vcpkg
   C:\vcpkg\bootstrap-vcpkg.bat -disableMetrics
   C:\vcpkg\vcpkg install tiff gtest --triplet x64-windows
   ```
   Si vcpkg est déjà installé, ne relancez pas `git clone` ni le bootstrap ; exécutez seulement la dernière commande.
4. **Qt 6 binaire avec aqt**. Installer Python si nécessaire, puis exécuter :
   ```bat
   python -m pip install --user aqtinstall
   python -m aqt install-qt windows desktop 6.10.3 win64_msvc2022_64 -O C:\Qt -m qtimageformats --archives qtbase qtimageformats
   ```
   Cette commande installe Qt Widgets, Concurrent et le plugin Qt Image Formats requis pour les fichiers TIFF.
5. **Variables d'environnement** utilisateur, une seule fois, puis rouvrir le terminal ou l'IDE :
   ```bat
   setx KIKIRPA_VCPKG_ROOT C:\vcpkg
   setx OpenCV_DIR C:\opencv\build
   setx QT_ROOT C:\Qt\6.10.3\msvc2022_64
   ```
   `KIKIRPA_VCPKG_ROOT` évite le conflit avec la variable `VCPKG_ROOT` que Visual Studio peut définir pour son propre vcpkg.
6. **Compiler et tester** avec `python scripts/demarrer.py --tests`, depuis n'importe quel terminal ([DEMARRER.md](DEMARRER.md) § 4). À la main : depuis un terminal « x64 Native Tools Command Prompt for VS 2022 », ou après avoir lancé `vcvars64.bat`, avec la console en UTF-8 :
   ```bat
   chcp 65001
   cmake --preset windows-aqt
   cmake --build --preset windows-aqt
   ctest --preset windows-aqt
   ```
   Lancez ces commandes depuis la racine du dépôt (le dossier qui contient `CMakePresets.json`). Le build est dans `build/windows-aqt/`. Les DLL de libtiff et GoogleTest sont copiées à côté des exécutables par vcpkg. Celle d'OpenCV doit être dans le `PATH` (`%OpenCV_DIR%\x64\vc16\bin`) ; `ctest --preset` l'ajoute tout seul.

**CLion** : *Settings → Build, Execution, Deployment → Toolchains*, choisir **Visual Studio** (pas MinGW). Les presets apparaissent ensuite dans *CMake → Profiles*.

## macOS (Homebrew)

Installer les dépendances une seule fois :

```bash
brew install cmake opencv@4 libtiff qtbase qtimageformats googletest
```

La formule `opencv` de Homebrew installe désormais OpenCV 5, qui n'est pas encore
pris en charge et sera refusé par CMake : il faut la formule `opencv@4`. Elle est
*keg-only* (Homebrew ne la lie pas dans `/opt/homebrew`), donc le preset **macos**
définit `OpenCV_DIR` vers `/opt/homebrew/opt/opencv@4/lib/cmake/opencv4` (Apple Silicon).
Si `opencv` (version 5) est aussi installé, ce chemin passe en premier et c'est bien OpenCV 4 qui est trouvé.

Dans VS Code, choisir le preset **macos** lorsqu'il est demandé, ou utiliser :

```bash
cmake --preset macos -DONNXRUNTIME_ROOT=<dossier>
cmake --build --preset macos
ctest --preset macos
```

Le preset utilise les chemins Homebrew de Qt (`qtbase` et `qtimageformats`) sur Apple Silicon
(`/opt/homebrew`) et Intel (`/usr/local`), ainsi que le chemin Apple Silicon pour `OpenCV_DIR`
(sur Mac Intel, ajouter `-DOpenCV_DIR=/usr/local/opt/opencv@4/lib/cmake/opencv4`). Le build est généré dans `build/macos/`.

Pour l'exécution locale de l'application ou en cas de problème lié aux plugins Qt sous macOS, voir [RunOnMacos.md](building/RunOnMacos.md).

## Linux (Ubuntu 24.04)

```bash
sudo apt-get install build-essential cmake ninja-build libopencv-dev libtiff-dev libjpeg-dev nlohmann-json3-dev \
    qt6-base-dev qt6-image-formats-plugins libgtest-dev
cmake --preset linux -DONNXRUNTIME_ROOT=<dossier>
cmake --build --preset linux
ctest --preset linux
```

`libopencv-dev` doit fournir OpenCV 4.x. La configuration CMake refuse OpenCV 5,
qui n'est pas pris en charge. C'est la configuration de la CI
(`.github/workflows/build-test.yml`).

### Vérifications clang-tidy

Pour activer clang-tidy pendant l'ensemble d'une compilation locale :

```bash
sudo apt-get install clang clang-tidy
cmake --preset linux-clang-tidy
cmake --build --preset linux-clang-tidy
```

Le fichier `.clang-tidy` active les contrôles `bugprone`, `clang-analyzer` et
`performance`, ainsi que les vérifications de conventions de nommage, de
longueur et d'imbrication des fonctions, de nombres magiques, de casts C et
d'includes inutilisés. Il vérifie aussi quelques pratiques C++ (`std::make_unique`,
`override`, `nullptr`, retours anticipés et absence de `catch` vide). Les seuils
de longueur, d'imbrication et de paramètres reprennent les repères de
[`CONVENTIONS.md`](CONVENTIONS.md); les règles qui ne peuvent pas être contrôlées
automatiquement restent à vérifier en revue de code. Les parties du code qui ne
sont pas encore migrées peuvent aussi produire des diagnostics. Ceux-ci sont
affichés pendant la compilation et ne font pas échouer le build par défaut.
Pour activer cette vérification dans un autre build CMake Clang, ajouter
`-DENABLE_CLANG_TIDY=ON` à la configuration. La GitHub Action CI exécute aussi
clang-tidy uniquement sur les fichiers C++ qu'une branche ou une pull request
modifie par rapport à `main`, et fait échouer le job si un diagnostic est émis.
Les dossiers `include/frontend/`, `src/frontend/` et `tests/frontend/` possèdent
leur propre `.clang-tidy` qui désactive 9 règles incompatibles avec les conventions Qt
(notamment `readability-identifier-naming`, `readability-function-size`,
`readability-magic-numbers` et `misc-include-cleaner`).

## ONNX Runtime et modèle LightGlue

Sous Windows, rien à installer : à la première configuration, CMake télécharge ONNX Runtime 1.20.1 dans `build/.../_deps`, en vérifiant son empreinte. Si les tests sont activés, il télécharge aussi le modèle de test (environ 63 Mo) dans `build/.../models`. Une connexion internet est donc nécessaire la première fois.

> **Les archives GitHub d'ONNX Runtime ne sont plus disponibles** (404).
> - Windows : CMake télécharge le paquet NuGet officiel de Microsoft, `Microsoft.ML.OnnxRuntime` 1.20.1 (environ 108 Mo, empreinte SHA512 vérifiée). Rien ne change pour l'utilisateur.
> - Linux et macOS : la configuration échoue tant qu'on ne fournit pas une installation d'ONNX Runtime avec `-DONNXRUNTIME_ROOT=<dossier>`, un dossier qui contient `include/` et `lib/` (par exemple une archive 1.20.1 déjà extraite).
> - La CI Linux installe le paquet Debian trixie (`libonnxruntime-dev`, version **1.21.0**) et configure avec `-DONNXRUNTIME_ROOT=/usr`. C'est une autre version que sous Windows : les résultats LightGlue peuvent différer légèrement. À ne pas reproduire sur un poste de développement (dépôt Debian ajouté à Ubuntu).

Pour travailler hors ligne, indiquer des fichiers déjà présents :

```bash
cmake --preset <preset> -DONNXRUNTIME_ROOT=<dossier> -DLIGHTGLUE_TEST_MODEL=<fichier.onnx>
```

Sous Windows, `System32` contient souvent un `onnxruntime.dll` plus ancien, chargé avant le `PATH` : CMake copie donc les DLL à côté des exécutables. Le modèle et sa provenance sont indiqués dans [LightGlueStep.md](steps/LightGlueStep.md).

## Désactiver les tests unitaires

GoogleTest est obligatoire, sauf si les tests sont désactivés :

```bash
cmake --preset <preset> -DBUILD_TESTING=OFF
```

Remplacer `<preset>` par celui de son système : `windows-aqt`, `linux` ou `macos`.

## Organisation du build

| Fichier | Rôle |
|---|---|
| `CMakeLists.txt` | Point d'entrée : inclut les fichiers de `cmake/` dans l'ordre et déclare l'exécutable `stitching` (nom provisoire). |
| `cmake/clang_tidy.cmake` | Option `ENABLE_CLANG_TIDY`. |
| `cmake/dependencies_manager.cmake` | Recherche d'OpenCV, libtiff, libjpeg, Qt 6 (`Widgets`, `Concurrent`, `Gui` et plugin `qtimageformats`) ; configuration d'ONNX Runtime et téléchargement de `nlohmann_json` s'il manque. |
| `cmake/backend.cmake` | Bibliothèque `kikirpa_backend` (tout `src/backend/`), LightGlue compris. |
| `cmake/frontend.cmake` | Bibliothèque `kikirpa_frontend` (`src/frontend/`, Qt). |
| `cmake/tests_runner.cmake` | GoogleTest et un `add_subdirectory` par dossier de `tests/`. |
| `cmake/install.cmake` | Installation de `stitching` dans `bin/`. |

Un exécutable de test se lie à `kikirpa_backend` (voir `tests/brightness_equalization/CMakeLists.txt`).
