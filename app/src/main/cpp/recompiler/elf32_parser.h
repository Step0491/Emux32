#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include <elf.h>

namespace emux::recompiler {

struct Elf32LoadSegment {
    uint32_t vaddr{0};
    uint32_t memsz{0};
    uint32_t filesz{0};
    uint32_t offset{0};
    uint32_t flags{0};
    uint32_t align{0x1000};
};

struct Elf32SymbolInfo {
    std::string name;
    uint32_t value{0};     // Virtual address (bit 0 = 1 if Thumb function)
    uint32_t size{0};
    uint8_t type{0};       // STT_FUNC, STT_OBJECT, etc.
    uint8_t bind{0};       // STB_GLOBAL, STB_WEAK, etc.
    uint16_t shndx{0};
    uint32_t symIndex{0};

    bool isFunction() const { return type == STT_FUNC; }
    bool isThumb() const { return (value & 1u) != 0; }
    uint32_t address() const { return value & ~1u; }
};

struct Elf32RelocInfo {
    uint32_t offset{0};    // Guest vaddr (rebased by guestBias)
    uint32_t type{0};      // R_ARM_*
    uint32_t symIndex{0};
    std::string symName;
};

struct Elf32Image {
    std::string path;
    uint16_t machine{0};
    uint16_t type{0};
    uint32_t guestBias{0}; // Non-overlapping load bias in 512MB guest arena
    uint32_t entryPoint{0};

    uint32_t minVaddr{0};
    uint32_t maxVaddr{0};
    std::vector<uint8_t> flatImage; // Indexed by (vaddr - minVaddr)

    std::vector<Elf32LoadSegment> segments;
    std::vector<std::string> neededLibs;
    std::vector<Elf32SymbolInfo> exports;
    std::vector<Elf32SymbolInfo> imports;
    std::vector<Elf32RelocInfo> relocations;

    // Map from GOT/PLT slot vaddr -> imported symbol name
    std::unordered_map<uint32_t, std::string> importSlotMap;
    // Map from PLT stub vaddr -> imported symbol name
    std::unordered_map<uint32_t, std::string> pltStubMap;

    struct CodeRange {
        uint32_t start{0};
        uint32_t end{0};
    };
    std::vector<CodeRange> codeRanges;

    uint32_t initFunc{0};
    std::vector<uint32_t> initArray;
    uint32_t finiFunc{0};
    std::vector<uint32_t> finiArray;
    uint32_t exidxVaddr{0};
    uint32_t exidxCount{0};

    bool readU32(uint32_t vaddr, uint32_t& out) const;
    bool readU16(uint32_t vaddr, uint16_t& out) const;
    const uint8_t* ptrAt(uint32_t vaddr, size_t len = 1) const;
};

class Elf32Parser {
public:
    bool parseFile(const std::string& filePath, uint32_t guestBias, Elf32Image& outImage, std::string& outError);
    bool parseMemory(const uint8_t* data, size_t size, const std::string& name, uint32_t guestBias, Elf32Image& outImage, std::string& outError);

private:
    const char* readDynString(const Elf32Image& img, uint32_t strtabVaddr, uint32_t strsz, uint32_t offset) const;
    void detectPltStubs(Elf32Image& img, uint32_t pltStart, uint32_t pltEnd) const;
};

} // namespace emux::recompiler
