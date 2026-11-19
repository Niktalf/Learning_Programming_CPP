#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include "chat/archive.hpp"

namespace chat {

// Этап 11: выгрузка истории в каталог — файл на комнату, имя — имя комнаты
// без «#» и с расширением .log. Каталог создаётся при первой выгрузке.
// Повторная выгрузка комнаты перезаписывает файл: это снимок, а не журнал.
class FileArchive final : public IArchiveSink {
public:
    explicit FileArchive(std::filesystem::path directory) : directory_(std::move(directory)) {}
    std::string write(std::string_view room, std::span<const std::string> lines) override;

private:
    std::filesystem::path directory_;
};

}  // namespace chat
