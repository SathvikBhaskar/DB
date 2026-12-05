#include "storage/engine.h"
#include <spdlog/spdlog.h>

#include <exception>
#include <iostream>
#include <string_view>

namespace {

void usage(std::ostream& out) {
    out << "Usage: ignis <directory> put <key> <value>\n"
           "       ignis <directory> get <key>\n"
           "       ignis <directory> delete <key>\n"
           "       ignis <directory> flush\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        usage(std::cout);
        return 0;
    }
    if (argc < 3) {
        usage(std::cerr);
        return 1;
    }
    const std::string_view command(argv[2]);
    const bool put = command == "put" && argc == 5;
    const bool get = command == "get" && argc == 4;
    const bool remove = command == "delete" && argc == 4;
    const bool flush = command == "flush" && argc == 3;
    if (!put && !get && !remove && !flush) {
        usage(std::cerr);
        return 1;
    }

    try {
        spdlog::set_level(spdlog::level::err);
        ignis::LSMEngine engine(argv[1], 0);
        if (put) engine.put(argv[3], argv[4]);
        else if (remove) engine.remove(argv[3]);
        else if (flush) engine.flushMemTable();
        else {
            const auto value = engine.get(argv[3]);
            if (!value) {
                std::cerr << "Key not found\n";
                return 2;
            }
            std::cout << *value << '\n';
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "ignis: " << e.what() << '\n';
        return 1;
    }
}
