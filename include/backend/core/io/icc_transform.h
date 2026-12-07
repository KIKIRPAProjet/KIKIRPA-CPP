// include/backend/core/io/icc_transform.h
#pragma once

#include <opencv2/core/mat.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace IONs {

    // Vérifie un vrai profil ICC d'entrée RGB ou gris. Renvoie son nombre de canaux (0 si invalide).
    int getIccChannelCount(const std::vector<std::uint8_t>& profile, std::string& errorMessage);
    std::vector<std::uint8_t> makeSrgbProfile();

    // Transformation réutilisable lcms2 : gris/RGB 16 bits vers RGB 16 bits. Réservée à un seul fil.
    class IccTransformClass {

        public:
            IccTransformClass();
            ~IccTransformClass();
            IccTransformClass(const IccTransformClass&) = delete;
            IccTransformClass& operator=(const IccTransformClass&) = delete;
            bool initialize(const std::vector<std::uint8_t>& source, const std::vector<std::uint8_t>& reference,
                            std::string& errorMessage);
            bool apply(const cv::Mat& input, cv::Mat& output, std::string& errorMessage) const;

        private:
            struct Implementation;
            std::unique_ptr<Implementation> implementation;

    };

}
