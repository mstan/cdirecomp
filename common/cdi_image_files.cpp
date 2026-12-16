/* Data-file resolution through recomp-image-core's public CUE parser. */
#include "disc_parser.h"

#include <recomp_image/cue_sheet.hpp>

#include <cstdio>
#include <filesystem>
#include <string>

extern "C" bool cdi_image_data_file(const char *image_path, char *out, size_t capacity) {
    if (!image_path || !out || !capacity) return false;
    try {
        const std::filesystem::path path(image_path);
        std::string data = image_path;
        if (recomp_image::path_has_extension_ci(path, ".cue")) {
            const recomp_image::CueSheet sheet = recomp_image::parse_cue_sheet(path);
            if (!sheet.opened || sheet.files.empty()) return false;
            data = sheet.files[sheet.data_file_index()].path.string();
        }
        return std::snprintf(out, capacity, "%s", data.c_str()) < static_cast<int>(capacity);
    } catch (...) {
        return false;
    }
}
