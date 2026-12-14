// include/backend/core/io/work_directory.h
#pragma once

#include <filesystem>
#include <string>

namespace IONs {

    // Dossier de travail du logiciel, indépendant du dossier des photos (issue #204 : un musée n'écrit jamais à côté
    // des originaux, qui peuvent être sur un disque en lecture seule ou dans des archives).
    //
    //   <Documents>/KIK-IRPA Assemblage/
    //   ├── <projet>/              dossier proposé pour enregistrer le .kikproj et pour exporter (interface)
    //   └── .cache/
    //       ├── <nom>_<id>/        tout ce que le calcul d'un projet produit : pyramids/, mosaic/, checkpoints/,
    //       │                      script ; reconstructible, vidé par « Libérer l'espace »
    //       ├── <script>_<id>/     même chose pour un script lancé par la ligne de commande
    //       └── _default/          steps lancés sans dossier de cache (bibliothèque appelée directement)
    //
    // La variable d'environnement KIKIRPA_WORK_DIRECTORY, si elle est définie et non vide, remplace la racine : les
    // tests l'utilisent pour ne jamais écrire dans les Documents de l'utilisateur.

    // Nom du dossier de travail dans les Documents.
    inline constexpr const char* WORK_DIRECTORY_NAME = "KIK-IRPA Assemblage";

    // <Documents>/KIK-IRPA Assemblage, ou KIKIRPA_WORK_DIRECTORY. Ne crée rien. Lève std::runtime_error si le dossier
    // Documents de l'utilisateur ne peut pas être déterminé.
    std::filesystem::path workDirectory();

    // <travail>/.cache/<cacheKey>. Lève std::invalid_argument si la clé n'est pas valide (isValidCacheKey) : une
    // clé lue dans un .kikproj ne doit jamais désigner autre chose qu'un sous-dossier direct du cache.
    std::filesystem::path cacheDirectoryForKey(const std::string& cacheKey);

    // Une clé de cache est un seul nom de dossier, déjà sûr : non vide, sans séparateur ni caractère interdit, ni
    // « . » ou « .. », ni nom réservé par Windows (safeFileStem la rend inchangée). Exception : COM¹ à COM³ et LPT¹ à
    // LPT³ restent acceptés, pour que les clés tirées avant qu'ils soient écartés gardent leur cache et leur reprise.
    bool isValidCacheKey(const std::string& cacheKey);

    // true si `directory` est un sous-dossier direct de <travail>/.cache, nommé par une clé valide, une fois les
    // liens et jonctions résolus. Garde des suppressions : « Libérer l'espace » ne vide rien d'autre.
    bool isProjectCacheDirectory(const std::filesystem::path& directory);

    // <travail>/.cache/_default : cache des steps dont le paramètre cacheDirectory est vide.
    std::filesystem::path defaultCacheDirectory();

    // <travail>/<nom du projet rendu sûr> : dossier proposé pour le .kikproj et les exports d'un projet.
    std::filesystem::path projectDirectory(const std::string& projectName);

    // Nom utilisable comme nom de dossier ou de fichier sur tous les systèmes : les caractères interdits par Windows
    // (\ / : * ? " < > | et les caractères de contrôle) deviennent des tirets, les espaces et points de début et de
    // fin sont retirés, et un nom réservé par Windows (CON, PRN, AUX, NUL, COM1 à COM9, LPT1 à LPT9, COM¹ à COM³, LPT¹ à LPT³, même suivi
    // d'une extension) reçoit un « _ » devant. Les lettres accentuées sont gardées. Vide : "projet".
    std::string safeFileStem(const std::string& name);

    // Clé de cache d'un nouveau projet : "<nom sûr>_<8 chiffres hexadécimaux aléatoires>". Tirée une fois, à la
    // création, puis enregistrée dans le projet : renommer ou déplacer le projet ne change pas son cache.
    std::string newProjectCacheKey(const std::string& projectName);

    // Clé de cache d'un script lancé par la ligne de commande : "<nom du fichier sans extension>_<empreinte de son
    // chemin absolu>". Le même script relancé retrouve donc son cache (et sa reprise), deux scripts de même nom dans
    // deux dossiers n'en partagent pas.
    std::string scriptCacheKey(const std::filesystem::path& scriptFile);

}
