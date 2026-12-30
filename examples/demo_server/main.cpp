#include "httpserver/build_info.h"

#include <iostream>
#include <string_view>

namespace {

void printUsage(std::ostream& out, const char* prog) {
    out << "Usage: " << prog << " [--version] [--help]\n";
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc == 1) {
        printUsage(std::cout, argv[0]);
        return 0;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--version") {
            std::cout << httpserver::formatBuildInfo() << '\n';
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout, argv[0]);
            return 0;
        }
        std::cerr << "Error: unknown argument '" << arg << "'\n";
        printUsage(std::cerr, argv[0]);
        return 2;
    }

    return 0;
}
