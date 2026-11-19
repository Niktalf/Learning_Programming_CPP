#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace chat {

// Этап 11: порт выгрузки истории комнаты (/archive). Объявлен в прикладном
// слое — рядом с тем, кто им пользуется (Server); реализация с файлами — в
// infrastructure (FileArchive), в тестах — в памяти.
//
// Пишет всегда без замков чата: Server снимает копию истории под замком
// шарда, отпускает его и только потом отдаёт копию сюда, в фоновом потоке.
class IArchiveSink {
public:
    virtual ~IArchiveSink() = default;
    // Записать строки истории комнаты. Возвращает, куда записано, — для
    // ответа администратору. Бросает, если записать не удалось.
    virtual std::string write(std::string_view room, std::span<const std::string> lines) = 0;

protected:
    IArchiveSink() = default;
    IArchiveSink(const IArchiveSink&) = default;
    IArchiveSink& operator=(const IArchiveSink&) = default;
};

}  // namespace chat
