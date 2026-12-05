#include "chat/file_archive.hpp"

#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>

#include "chat/errors.hpp"

namespace chat {

std::string FileArchive::write(std::string_view room, std::span<const std::string> lines) {
    std::filesystem::create_directories(directory_);
    const std::string_view name = room.starts_with('#') ? room.substr(1) : room;
    const std::filesystem::path path = directory_ / (std::string(name) + ".log");
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        throw ChatError("cannot open archive " + path.string());
    }
    for (const std::string& line : lines) {
        out << line << '\n';
    }
    out.flush();
    if (!out) {
        throw ChatError("cannot write archive " + path.string());
    }
    return path.string();
}

}  // namespace chat
