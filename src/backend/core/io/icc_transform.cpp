// src/backend/core/io/icc_transform.cpp
#include "core/io/icc_transform.h"

#include <lcms2.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>

#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <string>
#include <vector>

namespace IONs {

    namespace {

        struct ProfileDeleter {
            void operator()(void* profile) const { cmsCloseProfile(profile); }
        };
        using Profile = std::unique_ptr<void, ProfileDeleter>;

        Profile openProfile(const std::vector<std::uint8_t>& bytes) {
            if (bytes.empty() || bytes.size() > std::numeric_limits<cmsUInt32Number>::max()) return {};
            return Profile(cmsOpenProfileFromMem(bytes.data(), static_cast<cmsUInt32Number>(bytes.size())));
        }

        int channelCount(cmsHPROFILE profile) {
            const auto signature = cmsGetColorSpace(profile);
            if (signature == cmsSigRgbData) return 3;
            if (signature == cmsSigGrayData) return 1;
            return 0;
        }

    }

    struct IccTransformClass::Implementation {
        cmsHTRANSFORM transform = nullptr;
        int channels = 0;
        ~Implementation() { if (transform) cmsDeleteTransform(transform); }
    };

    int getIccChannelCount(const std::vector<std::uint8_t>& bytes, std::string& errorMessage) {
        const auto profile = openProfile(bytes);
        const bool usable = profile &&
            (cmsIsIntentSupported(profile.get(), INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_INPUT) ||
             cmsIsIntentSupported(profile.get(), INTENT_PERCEPTUAL, LCMS_USED_AS_INPUT));
        const int channels = usable ? channelCount(profile.get()) : 0;
        errorMessage = channels ? "" : "invalid or unsupported ICC profile (RGB or gray required)";
        return channels;
    }

    std::vector<std::uint8_t> makeSrgbProfile() {
        const Profile profile(cmsCreate_sRGBProfile());
        cmsUInt32Number size = 0;
        if (!profile || !cmsSaveProfileToMem(profile.get(), nullptr, &size))
            throw std::runtime_error("cannot create the sRGB reference profile");
        std::vector<std::uint8_t> bytes(size);
        if (!cmsSaveProfileToMem(profile.get(), bytes.data(), &size))
            throw std::runtime_error("cannot serialize the sRGB reference profile");
        return bytes;
    }

    IccTransformClass::IccTransformClass() : implementation(std::make_unique<Implementation>()) {}
    IccTransformClass::~IccTransformClass() = default;

    bool IccTransformClass::initialize(const std::vector<std::uint8_t>& source,
                                     const std::vector<std::uint8_t>& reference, std::string& errorMessage) {
        errorMessage.clear();
        implementation = std::make_unique<Implementation>();
        const auto input = openProfile(source);
        const auto output = openProfile(reference);
        const int channels = input ? channelCount(input.get()) : 0;
        if (!channels || !output || channelCount(output.get()) != 3) {
            errorMessage = "cannot build ICC conversion to an RGB reference";
            return false;
        }
        implementation->channels = channels;
        // Intention relative : les pixels communs à deux profils restent comparables, sans réduction à 8 bits.
        implementation->transform = cmsCreateTransform(input.get(), channels == 1 ? TYPE_GRAY_16 : TYPE_RGB_16,
                                                       output.get(), TYPE_RGB_16, INTENT_RELATIVE_COLORIMETRIC, 0);
        if (implementation->transform) return true;
        errorMessage = "lcms2 cannot create the ICC transform";
        return false;
    }

    bool IccTransformClass::apply(const cv::Mat& input, cv::Mat& output, std::string& errorMessage) const {
        errorMessage.clear();
        if (!implementation->transform || input.depth() != CV_16U || input.channels() != implementation->channels) {
            errorMessage = "ICC conversion requires matching 16-bit input channels";
            output.release();
            return false;
        }
        cv::Mat converted(input.size(), CV_16UC3);
        for (int row = 0; row < input.rows; ++row)
            cmsDoTransform(implementation->transform, input.ptr(row), converted.ptr(row), static_cast<cmsUInt32Number>(input.cols));
        output = std::move(converted);
        return true;
    }

}
