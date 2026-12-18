#pragma once

#include "a64_emitter.h"
#include "elf32_parser.h"

#include <cstdint>
#include <string>
#include <vector>

namespace emux::recompiler {

class Elf64Writer {
public:
    static bool writeSharedLibrary(
        const std::string& outputPath,
        const Elf32Image& sourceImage,
        const A64EmitResult& emitted,
        std::string& outError
    );

    static bool writeStubSharedLibrary(
        const std::string& outputPath,
        const Elf32Image& sourceImage,
        uint32_t& outExportedCount,
        std::string& outError
    );
};

} // namespace emux::recompiler
