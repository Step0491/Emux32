#include "elf64_writer.h"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <unordered_set>

namespace emux::recompiler {

namespace {

constexpr uint64_t kPageAlign = 0x4000ULL;

inline uint64_t alignUp(uint64_t val, uint64_t align) {
    return (val + align - 1) & ~(align - 1);
}

inline uint32_t elfHash(const char* name) {
    uint32_t h = 0, g = 0;
    while (*name) {
        h = (h << 4) + static_cast<uint8_t>(*name++);
        if ((g = h & 0xF0000000u) != 0) {
            h ^= g >> 24;
        }
        h &= ~g;
    }
    return h;
}

std::vector<uint32_t> buildSysvHash(const std::vector<std::string>& symNames) {
    uint32_t nchain = static_cast<uint32_t>(symNames.size());
    uint32_t nbucket = std::max<uint32_t>(1u, nchain);
    std::vector<uint32_t> table(2 + nbucket + nchain, 0);
    table[0] = nbucket;
    table[1] = nchain;

    uint32_t* buckets = table.data() + 2;
    uint32_t* chains = buckets + nbucket;

    for (uint32_t i = 1; i < nchain; ++i) {
        uint32_t h = elfHash(symNames[i].c_str()) % nbucket;
        chains[i] = buckets[h];
        buckets[h] = i;
    }
    return table;
}

bool isAndroidSystemLib(const std::string& lib) {
    static const std::unordered_set<std::string> kSysLibs = {
        "libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so",
        "libandroid.so", "libEGL.so", "libGLESv1_CM.so", "libGLESv2.so",
        "libGLESv3.so", "libOpenSLES.so", "libjnigraphics.so", "libstdc++.so"
    };
    return kSysLibs.count(lib) > 0;
}

} // namespace

bool Elf64Writer::writeSharedLibrary(
    const std::string& outputPath,
    const Elf32Image& sourceImage,
    const A64EmitResult& emitted,
    std::string& outError
) {
    std::vector<uint8_t> dynstr;
    auto addStr = [&](const std::string& s) -> uint32_t {
        uint32_t off = static_cast<uint32_t>(dynstr.size());
        dynstr.insert(dynstr.end(), s.begin(), s.end());
        dynstr.push_back('\0');
        return off;
    };
    addStr("");

    // DT_NEEDED: always include libemux_shim.so + core Android libs + any system libs from sourceImage
    std::vector<std::string> needed = {"libemux_shim.so", "libc.so", "libm.so", "libdl.so", "liblog.so"};
    for (const auto& lib : sourceImage.neededLibs) {
        if (isAndroidSystemLib(lib) && std::find(needed.begin(), needed.end(), lib) == needed.end()) {
            needed.push_back(lib);
        }
    }
    std::vector<uint32_t> neededOffsets;
    for (const auto& lib : needed) {
        neededOffsets.push_back(addStr(lib));
    }

    // Exported symbols + internal metadata symbols
    std::vector<std::string> symNames = {""};
    std::vector<uint32_t> symNameOffsets = {0};
    for (const auto& exp : emitted.exports) {
        symNames.push_back(exp.name);
        symNameOffsets.push_back(addStr(exp.name));
    }
    const size_t metaStartIdx = symNames.size();
    const char* metaNames[] = {
        "__emux_lookup_table",
        "__emux_lookup_count",
        "__emux_text_offset",
        "__emux_guest_data_offset",
        "__emux_guest_min_vaddr"
    };
    for (const char* mn : metaNames) {
        symNames.emplace_back(mn);
        symNameOffsets.push_back(addStr(mn));
    }

    std::vector<uint32_t> hashTable = buildSysvHash(symNames);
    const size_t hashBytes = hashTable.size() * sizeof(uint32_t);
    const size_t dynsymBytes = symNames.size() * sizeof(Elf64_Sym);
    const size_t dynstrBytes = dynstr.size();

    // PT_LOAD[0] (RX)
    constexpr uint16_t kPhnum = 4;
    const uint64_t phdrOff = sizeof(Elf64_Ehdr);
    const uint64_t hashOff = alignUp(phdrOff + kPhnum * sizeof(Elf64_Phdr), 8);
    const uint64_t dynsymOff = alignUp(hashOff + hashBytes, 8);
    const uint64_t dynstrOff = dynsymOff + dynsymBytes;
    const uint64_t textOff = alignUp(dynstrOff + dynstrBytes, 16);
    const uint64_t textSize = emitted.textBytes.empty() ? 4ULL : emitted.textBytes.size();
    const uint64_t rxEnd = textOff + textSize;

    // PT_LOAD[1] (RW)
    const uint64_t rwOff = alignUp(rxEnd, kPageAlign);
    const uint64_t rwVaddr = rwOff;
    const uint64_t dynamicOff = rwOff;

    std::vector<Elf64_Dyn> dynEntries;
    auto pushDyn = [&](Elf64_Sxword tag, Elf64_Xword val) {
        Elf64_Dyn d{};
        d.d_tag = tag;
        d.d_un.d_val = val;
        dynEntries.push_back(d);
    };
    for (uint32_t off : neededOffsets) {
        pushDyn(DT_NEEDED, off);
    }
    pushDyn(DT_HASH, hashOff);
    pushDyn(DT_STRTAB, dynstrOff);
    pushDyn(DT_SYMTAB, dynsymOff);
    pushDyn(DT_STRSZ, dynstrBytes);
    pushDyn(DT_SYMENT, sizeof(Elf64_Sym));
    pushDyn(DT_FLAGS_1, DF_1_NOW);
    pushDyn(DT_NULL, 0);

    const uint64_t dynamicSize = dynEntries.size() * sizeof(Elf64_Dyn);
    const uint64_t metaVarsOff = alignUp(dynamicOff + dynamicSize, 8);
    const uint64_t metaVarsSize = 4ULL * sizeof(uint64_t); // count, textOff, guestDataOff, guestMinVaddr
    const uint64_t lookupOff = alignUp(metaVarsOff + metaVarsSize, 8);
    const uint64_t lookupSize = emitted.lookupTable.size() * sizeof(GuestToA64Entry);
    const uint64_t guestDataOff = alignUp(lookupOff + lookupSize, 16);
    const uint64_t guestDataSize = sourceImage.flatImage.size();
    const uint64_t totalFileSize = guestDataOff + guestDataSize;

    std::vector<uint8_t> outBuf(totalFileSize, 0);

    // Elf64_Ehdr
    Elf64_Ehdr ehdr{};
    std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
    ehdr.e_ident[EI_CLASS] = ELFCLASS64;
    ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
    ehdr.e_ident[EI_VERSION] = EV_CURRENT;
    ehdr.e_ident[EI_OSABI] = ELFOSABI_NONE;
    ehdr.e_type = ET_DYN;
    ehdr.e_machine = EM_AARCH64;
    ehdr.e_version = EV_CURRENT;
    ehdr.e_entry = textOff;
    ehdr.e_phoff = phdrOff;
    ehdr.e_ehsize = sizeof(Elf64_Ehdr);
    ehdr.e_phentsize = sizeof(Elf64_Phdr);
    ehdr.e_phnum = kPhnum;
    ehdr.e_shentsize = sizeof(Elf64_Shdr);
    ehdr.e_shstrndx = SHN_UNDEF;
    std::memcpy(outBuf.data(), &ehdr, sizeof(ehdr));

    // Elf64_Phdr[4]
    Elf64_Phdr phdrs[kPhnum]{};
    phdrs[0].p_type = PT_LOAD;
    phdrs[0].p_flags = PF_R | PF_X;
    phdrs[0].p_offset = 0;
    phdrs[0].p_vaddr = 0;
    phdrs[0].p_paddr = 0;
    phdrs[0].p_filesz = rxEnd;
    phdrs[0].p_memsz = rxEnd;
    phdrs[0].p_align = kPageAlign;

    phdrs[1].p_type = PT_LOAD;
    phdrs[1].p_flags = PF_R | PF_W;
    phdrs[1].p_offset = rwOff;
    phdrs[1].p_vaddr = rwVaddr;
    phdrs[1].p_paddr = rwVaddr;
    phdrs[1].p_filesz = totalFileSize - rwOff;
    phdrs[1].p_memsz = totalFileSize - rwOff;
    phdrs[1].p_align = kPageAlign;

    phdrs[2].p_type = PT_DYNAMIC;
    phdrs[2].p_flags = PF_R | PF_W;
    phdrs[2].p_offset = dynamicOff;
    phdrs[2].p_vaddr = dynamicOff;
    phdrs[2].p_paddr = dynamicOff;
    phdrs[2].p_filesz = dynamicSize;
    phdrs[2].p_memsz = dynamicSize;
    phdrs[2].p_align = 8;

    phdrs[3].p_type = PT_GNU_STACK;
    phdrs[3].p_flags = PF_R | PF_W;
    phdrs[3].p_align = 16;

    std::memcpy(outBuf.data() + phdrOff, phdrs, sizeof(phdrs));
    std::memcpy(outBuf.data() + hashOff, hashTable.data(), hashBytes);

    // .dynsym
    std::vector<Elf64_Sym> syms(symNames.size());
    std::memset(syms.data(), 0, syms.size() * sizeof(Elf64_Sym));
    for (size_t i = 0; i < emitted.exports.size(); ++i) {
        Elf64_Sym& s = syms[i + 1];
        s.st_name = symNameOffsets[i + 1];
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        s.st_other = STV_DEFAULT;
        s.st_shndx = 1;
        s.st_value = textOff + emitted.exports[i].a64Offset;
        s.st_size = 16;
    }

    auto setObjSym = [&](size_t idx, uint64_t vaddr, uint64_t sz) {
        Elf64_Sym& s = syms[idx];
        s.st_name = symNameOffsets[idx];
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
        s.st_other = STV_DEFAULT;
        s.st_shndx = 2;
        s.st_value = vaddr;
        s.st_size = sz;
    };
    setObjSym(metaStartIdx + 0, lookupOff, lookupSize);
    setObjSym(metaStartIdx + 1, metaVarsOff + 0, 8);
    setObjSym(metaStartIdx + 2, metaVarsOff + 8, 8);
    setObjSym(metaStartIdx + 3, metaVarsOff + 16, 8);
    setObjSym(metaStartIdx + 4, metaVarsOff + 24, 8);

    std::memcpy(outBuf.data() + dynsymOff, syms.data(), dynsymBytes);
    std::memcpy(outBuf.data() + dynstrOff, dynstr.data(), dynstrBytes);

    if (!emitted.textBytes.empty()) {
        std::memcpy(outBuf.data() + textOff, emitted.textBytes.data(), emitted.textBytes.size());
    } else {
        uint32_t ret = 0xD65F03C0u;
        std::memcpy(outBuf.data() + textOff, &ret, 4);
    }

    std::memcpy(outBuf.data() + dynamicOff, dynEntries.data(), dynamicSize);

    // Metadata values
    uint64_t metaVals[4] = {
        static_cast<uint64_t>(emitted.lookupTable.size()),
        textOff,
        guestDataOff,
        static_cast<uint64_t>(sourceImage.minVaddr)
    };
    std::memcpy(outBuf.data() + metaVarsOff, metaVals, sizeof(metaVals));

    if (!emitted.lookupTable.empty()) {
        std::memcpy(outBuf.data() + lookupOff, emitted.lookupTable.data(), lookupSize);
    }

    if (!sourceImage.flatImage.empty()) {
        std::memcpy(outBuf.data() + guestDataOff, sourceImage.flatImage.data(), sourceImage.flatImage.size());
    }

    std::ofstream ofs(outputPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        outError = "Cannot open output ELF64 file for writing: " + outputPath;
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(outBuf.data()), static_cast<std::streamsize>(outBuf.size()));
    if (!ofs.good()) {
        outError = "Failed while writing ELF64 file: " + outputPath;
        return false;
    }

    return true;
}

} // namespace emux::recompiler
