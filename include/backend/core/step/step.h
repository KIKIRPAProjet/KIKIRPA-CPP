// include/backend/core/step/step.h
#pragma once

#include "core/step/data_store.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <functional>
#include <string>
#include <utility>

namespace StepNs {

    using Json = nlohmann::json;

    // Avancement interne d'un step (éléments traités, total et nom de phase en anglais).
    struct Progress {
        int completedCount = 0;
        int totalCount = 0;
        std::string phase;
    };

    // Étape d'un pipeline (classe abstraite). Un step lit ses entrées dans le DataStoreClass, s'exécute,
    // puis y écrit ses sorties. Son constructeur par défaut fixe sa configuration par défaut (voir ConfigNs::StepConfig).
    class StepClass {

        public:
            // Reçoit l'avancement interne d'un step.
            using ProgressCallback = std::function<void(const Progress&)>;

            explicit StepClass(const Json& initialConfig = {}) : configJson(initialConfig) {}
            virtual ~StepClass() = default;

            // Exécute le step. Renvoie false en cas d'échec (détail dans getResult()).
            virtual bool execute() = 0;

            // Applique un JSON { name, parameters, ... } à la configuration par défaut : seules les valeurs des
            // paramètres sont reprises (le reste est fixé par le step) ; un paramètre absent garde sa valeur.
            // Lève std::invalid_argument si le JSON est mal formé, si le nom ne correspond pas, si un paramètre
            // est inconnu ou si sa valeur n'a pas le type déclaré.
            virtual void importConfig(const Json& newConfig);

            // Compte rendu du dernier execute() (erreurs, compteurs...), affiché dans les messages du pipeline.
            virtual Json getResult() const { return result; }

            // Restaure le compte rendu d'un step sauté lors de la reprise du pipeline.
            void restoreResult(const Json& restoredResult) { result = restoredResult; }

            // Revérifie le compte rendu restauré d'un step sauté à la reprise, avec l'état actuel du step (ce que
            // buildPipeline lui a donné hors paramètres). Renvoie l'erreur qui arrête le pipeline comme un échec de ce
            // step, vide si le checkpoint reste valable. Peut mettre à jour le compte rendu. Par défaut : rien à revoir.
            virtual std::string checkRestoredResult() { return {}; }

            // Empreinte de ce que le step lit hors du pipeline (ex. fichiers sources : nom, taille, date). Enregistrée
            // dans le checkpoint : si elle change, le checkpoint est périmé. Par défaut nulle : seuls les paramètres comptent.
            virtual Json externalInputsFingerprint() const { return Json(); }

            // Version du format de ce que le step sauvegarde. Un step l'incrémente quand une sortie change de sens à
            // paramètres égaux : un checkpoint écrit avec une autre version, ou sans version (écrit avant), est périmé
            // et le step est refait. 0 par défaut, la valeur d'un manifest qui n'en a pas.
            virtual int checkpointFormatVersion() const { return 0; }

            const Json& getConfigJson() const { return configJson; }
            // Posé par le pipeline avant execute().
            void setDataStore(DataStoreClass& store) { dataStore = &store; }

            // Posé par le pipeline avant execute() pour suivre l'avancement interne du step.
            void setProgressCallback(ProgressCallback callback) { progressCallback = std::move(callback); }

        protected:
            Json configJson;   // { name, parameters, inputs, outputs }, voir ConfigNs::StepConfig
            Json result;
            DataStoreClass* dataStore = nullptr;   // non propriétaire : appartient au pipeline
            ProgressCallback progressCallback;

            // Valeur du paramètre `name`. Lève std::out_of_range s'il n'existe pas.
            Json getParameter(const std::string& name) const;

            // Signale l'avancement interne au pipeline si un observateur est branché.
            void reportProgress(const Progress& progress) const {
                if (progressCallback) progressCallback(progress);
            }

    };

}
