// Domain: test-support
// @spec SPEC-NATIVE-FUZZ
// Runs one fuzz entry over every file of its corpus, for the compilers without libFuzzer. Each
// input's name is printed first, so a crash names the file. An exception that leaves the entry
// ends the process like any other crash.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

int main(int argc, char** argv) {
    std::vector<std::filesystem::path> files;
    for (int i = 1; i < argc; ++i) {
        for (const auto& entry : std::filesystem::directory_iterator(argv[i])) {
            if (entry.is_regular_file()) files.push_back(entry.path());
        }
    }
    if (files.empty()) {
        std::cerr << "usage: " << argv[0] << " <corpus directory>...; no input found\n";
        return 2;
    }
    std::ranges::sort(files);
    for (const auto& file : files) {
        std::cout << file.filename().string() << std::endl;
        std::ifstream in(file, std::ios::binary);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const std::vector<std::uint8_t> input(bytes.begin(), bytes.end());
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::cout << files.size() << " input(s)\n";
    return 0;
}
