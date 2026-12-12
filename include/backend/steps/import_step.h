// include/backend/steps/import_step.h
#pragma once

#include "core/data/tile.h"
#include "core/memory/import_memory.h"
#include "core/step/step.h"

#include <nlohmann/json.hpp>   // IWYU pragma: keep (type complet de ImportInput::tiles)
#include <nlohmann/json_fwd.hpp>

#include <string>

namespace StepsNs {

    using Json = nlohmann::json;

    // Âge maximal par défaut, en jours, des pyramides gardées dans le cache (paramètre cacheMaxAgeDays).
    constexpr int DEFAULT_CACHE_MAX_AGE_DAYS = 15;

    // Valeurs initiales des paramètres du step.
    struct ImportInput {
        std::string path = "images/";   // dossier contenant les images
        // Expression régulière sur le nom du fichier : groupe 1 = colonne, groupe 2 = ligne (insensible à la casse).
        // Utilisée seulement si `tiles` est vide.
        std::string format = R"(img_C(\d+)_R(\d+)\.tif)";
        // Nombre de colonnes de la grille, utilisé seulement si `tiles` est vide et qu'aucun nom ne correspond à `format` :
        // les TIFF du dossier, triés par nom, remplissent alors la grille ligne par ligne. 0 : non donné.
        int columns = 0;
        // Liste des tuiles : [ { "file": "a.tif", "row": 0, "column": 0, "effectiveBitDepth": 12 }, ... ].
        // `effectiveBitDepth` est facultatif. Vide : les tuiles sont les fichiers de `path`, et leur case vient de leur
        // nom (`format`) ou de l'ordre des noms (`columns`).
        Json tiles = Json::array();
        // Âge maximal, en jours, des pyramides gardées dans le cache après un import réussi. 0 ou négatif : ne rien
        // supprimer sur l'âge. Les orphelines, dont l'image source a disparu, sont retirées dans tous les cas.
        int cacheMaxAgeDays = DEFAULT_CACHE_MAX_AGE_DAYS;
        // Dossier de cache du projet (core/io/work_directory.h) : les pyramides vont dans <cacheDirectory>/pyramids.
        // Vide : le cache par défaut du dossier de travail, <travail>/.cache/_default. Jamais à côté des images.
        std::string cacheDirectory;
        // 0 : profondeur utile inconnue. Une valeur déclarée est vérifiée contre les pixels observés.
        int effectiveBitDepth = 0;

        // Limites de génération des pyramides.
        MemoryNs::ImportMemoryLimits memoryLimits;
    };

    // Sortie du step.
    struct ImportOutput {
        DataNs::TileList tiles;   // une fiche par image, triées ligne par ligne puis colonne par colonne
    };

    // Premier step d'un pipeline : repère les images et crée la fiche de chaque tuile (TileClass) : son identifiant,
    // son fichier et sa case (ligne, colonne) dans la grille. Les steps suivants n'utilisent plus que l'identifiant.
    // Deux façons de donner les tuiles :
    //   - `tiles` non vide : la liste donne, pour chaque tuile, son fichier (relatif à `path`, ou absolu) et sa case.
    //     Les noms de fichiers sont libres ;
    //   - `tiles` vide : les fichiers de `path` dont le nom correspond à `format`, qui donne la colonne et la ligne. Si
    //     aucun nom ne correspond, les TIFF de `path`, triés par nom, remplissent la grille ligne par ligne sur
    //     `columns` colonnes : le nom des fichiers n'est jamais exigé.
    // Dans les deux cas, l'identifiant d'une tuile est son rang dans l'ordre ligne par ligne, puis colonne par colonne
    // (0, 1, 2...), calculé par le step.
    // Pour chaque image, il écrit un TIFF tuilé pyramidal <cacheDirectory>/pyramids/<nom>_<empreinte du chemin>_pyramid.tif
    // (cacheDirectory vide : <travail>/.cache/_default, voir core/io/work_directory.h)
    // (voir core/io/pyramid_cache.h), ou réutilise celui qui a été produit à partir de la version actuelle de l'image
    // (par un import précédent ou par l'interface) ; les steps suivants lisent la tuile à partir de lui, pas de
    // l'image d'origine. Les voisines (gauche, droite, haut, bas) sont déduites des cases. La génération
    // utilise des lots bornés par le nombre de cœurs, le nombre maximal de travailleurs et le budget mémoire estimé.
    //
    // À la fin d'un import réussi, il fait le ménage dans le cache : les pyramides dont la source a disparu, et
    // celles qui n'ont pas servi depuis `cacheMaxAgeDays` jours. Le ménage a lieu à la fin, et non au début, parce
    // que les pyramides de ce run viennent d'être employées : aucune n'est périmée, il n'y a donc pas de liste
    // d'exclusion à tenir. Un échec de ménage ne fait pas échouer l'import.
    //
    // Nom : "import".   Paramètres : path (string), format (string), columns (int), tiles (json),
    //                               cacheMaxAgeDays (int), cacheDirectory (string), effectiveBitDepth (int),
    //                               maximumWorkers (int), memoryBudgetMiB (int).
    // Entrées : aucune.   Sortie : "Tiles" (clé "tiles").
    // getResult() : "tiles" (nombre de tuiles), "placement" ("list", "fileName" ou "nameOrder"), "warnings" (tuiles
    //               différentes de la majorité, mémoire faible), "workerCount" (concurrence maximale retenue) et
    //               "removedCachedFiles" (fichiers retirés du cache à la fin), ou "error".
    // execute() renvoie false avec la cause dans getResult()["error"] si le dossier n'existe pas, si le format est
    // invalide (il doit avoir 2 groupes), si aucun nom ne correspond à `format` et que `columns` n'est pas donné, si le
    // dossier n'a aucun TIFF, si la liste `tiles` est mal formée, si deux tuiles occupent la même case, ou si une image
    // ou un TIFF est illisible.
    class ImportStepClass : public StepNs::StepClass {

        public:
            explicit ImportStepClass(const ImportInput& initialInput = {});
            bool execute() override;
            // Nom, taille et date des fichiers source, et présence de leur pyramide : une image ajoutée, retirée ou
            // modifiée périme le checkpoint, et un cache supprimé aussi, pour que l'import le reconstruise.
            Json externalInputsFingerprint() const override;
            const ImportOutput& getOutput() const { return output; }

        private:
            ImportOutput output;

    };

}
