#include "elf64_writer.h"
#include "emux_module_desc.h"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <unordered_set>

namespace emux::recompiler {

namespace {

constexpr uint64_t kPageAlign = 0x4000ULL;

#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif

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

uint32_t encodeAdrp(uint8_t rd, uint64_t pcVaddr, uint64_t targetVaddr) {
    int64_t pcPage = static_cast<int64_t>(pcVaddr & ~0xFFFULL);
    int64_t targetPage = static_cast<int64_t>(targetVaddr & ~0xFFFULL);
    int64_t deltaPages = (targetPage - pcPage) >> 12;
    uint32_t immlo = static_cast<uint32_t>(deltaPages) & 0x3u;
    uint32_t immhi = (static_cast<uint32_t>(deltaPages) >> 2) & 0x7FFFFu;
    return 0x90000000u | (immlo << 29) | (immhi << 5) | (rd & 31u);
}

uint32_t encodeLdr64PageOff(uint8_t rt, uint8_t rn, uint64_t targetVaddr) {
    uint32_t imm12 = static_cast<uint32_t>((targetVaddr & 0xFF8ULL) >> 3);
    return 0xF9400000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u);
}

uint32_t encodeAdd64PageOff(uint8_t rd, uint8_t rn, uint64_t targetVaddr) {
    uint32_t imm12 = static_cast<uint32_t>(targetVaddr & 0xFFFULL);
    return 0x91000000u | (imm12 << 10) | ((rn & 31u) << 5) | (rd & 31u);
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

    // DT_NEEDED (system libs + recompiled app .so dependencies so dlopen/System.loadLibrary loads them in order)
    std::vector<std::string> needed = {"libemux_shim.so", "libc.so", "libm.so", "libdl.so", "liblog.so"};
    for (const auto& lib : sourceImage.neededLibs) {
        if ((isAndroidSystemLib(lib) || lib.rfind("lib", 0) == 0) &&
            std::find(needed.begin(), needed.end(), lib) == needed.end()) {
            needed.push_back(lib);
        }
    }
    std::vector<uint32_t> neededOffsets;
    for (const auto& lib : needed) {
        neededOffsets.push_back(addStr(lib));
    }

    // Add import names used directly by PLT calls and guest GOT relocs into .dynstr
    std::vector<uint32_t> usedImportStrOffsets;
    usedImportStrOffsets.reserve(emitted.importNamesUsed.size());
    for (const auto& impName : emitted.importNamesUsed) {
        usedImportStrOffsets.push_back(addStr(impName));
    }

    std::vector<EmuxGuestImportSlot> guestImportSlots;
    guestImportSlots.reserve(sourceImage.importSlotMap.size());
    for (const auto& kv : sourceImage.importSlotMap) {
        EmuxGuestImportSlot slot{};
        slot.guestSlotVaddr = kv.first;
        slot.dynstrNameOffset = addStr(kv.second);
        guestImportSlots.push_back(slot);
    }

    // Build .dynsym:
    // [0] STN_UNDEF
    // [1 .. E] exported functions
    // [E+1 .. E+7] undefined shim imports (7 GOT slots)
    std::vector<std::string> symNames = {""};
    std::vector<uint32_t> symNameOffsets = {0};
    for (const auto& exp : emitted.exports) {
        symNames.push_back(exp.name);
        symNameOffsets.push_back(addStr(exp.name));
    }

    const size_t shimSymStartIdx = symNames.size();
    const char* shimNames[A64Emitter::kGotCount] = {
        "emux_shim_get_arena",
        "emux_shim_get_thread_sp",
        "emux_shim_init_module",
        "emux_shim_call_import",
        "emux_shim_dispatch_indirect",
        "emux_shim_syscall",
        "emux_shim_marshal_export_args",
        "emux_shim_lookup_target"
    };
    for (const char* sn : shimNames) {
        symNames.emplace_back(sn);
        symNameOffsets.push_back(addStr(sn));
    }

    std::vector<uint32_t> hashTable = buildSysvHash(symNames);
    const size_t hashBytes = hashTable.size() * sizeof(uint32_t);
    const size_t dynsymBytes = symNames.size() * sizeof(Elf64_Sym);
    const size_t dynstrBytes = dynstr.size();

    // Relocations in .rela.dyn:
    // - 7 R_AARCH64_GLOB_DAT for GOT[0..6]
    // - 1 R_AARCH64_RELATIVE for DT_INIT_ARRAY[0]
    // - 7 R_AARCH64_RELATIVE for pointer fields inside EmuxModuleDesc
    constexpr size_t kRelaCount = A64Emitter::kGotCount + 1 + 7;
    const size_t relaBytes = kRelaCount * sizeof(Elf64_Rela);

    std::vector<EmuxGuestExportSlot> guestExportSlots;
    guestExportSlots.reserve(emitted.exports.size());
    for (size_t i = 0; i < emitted.exports.size(); ++i) {
        guestExportSlots.push_back(EmuxGuestExportSlot{
            emitted.exports[i].guestVaddr,
            symNameOffsets[i + 1]
        });
    }

    // Guest DT_INIT + DT_INIT_ARRAY list
    std::vector<uint32_t> guestInitFuncs;
    if (sourceImage.initFunc) guestInitFuncs.push_back(sourceImage.initFunc);
    for (uint32_t fn : sourceImage.initArray) guestInitFuncs.push_back(fn);

    // PT_LOAD[0] (RX): Ehdr + Phdrs + .hash + .dynsym + .dynstr + .rela.dyn + .text
    constexpr uint16_t kPhnum = 4;
    const uint64_t phdrOff = sizeof(Elf64_Ehdr);
    const uint64_t hashOff = alignUp(phdrOff + kPhnum * sizeof(Elf64_Phdr), 8);
    const uint64_t dynsymOff = alignUp(hashOff + hashBytes, 8);
    const uint64_t dynstrOff = dynsymOff + dynsymBytes;
    const uint64_t relaOff = alignUp(dynstrOff + dynstrBytes, 8);
    const uint64_t textOff = alignUp(relaOff + relaBytes, 16);
    const uint64_t textSize = emitted.textBytes.empty() ? 4ULL : emitted.textBytes.size();
    const uint64_t rxEnd = textOff + textSize;

    // PT_LOAD[1] (RW): .dynamic + .init_array + .got + EmuxModuleDesc + lookupTable + importSlots + initFuncs + guestData
    const uint64_t rwOff = alignUp(rxEnd, kPageAlign);
    const uint64_t rwVaddr = rwOff;
    const uint64_t dynamicOff = rwOff;

    // Pre-calculate sizes of RW sub-regions
    const size_t numDynamic = neededOffsets.size() + 12; // needed + 11 tags + DT_NULL
    const uint64_t dynamicSize = numDynamic * sizeof(Elf64_Dyn);
    const uint64_t initArrayOff = alignUp(dynamicOff + dynamicSize, 8);
    const uint64_t initArraySize = sizeof(uint64_t);
    const uint64_t gotOff = alignUp(initArrayOff + initArraySize, 8);
    const uint64_t gotSize = A64Emitter::kGotCount * sizeof(uint64_t);
    const uint64_t moduleDescOff = alignUp(gotOff + gotSize, 8);
    const uint64_t moduleDescSize = sizeof(EmuxModuleDesc);
    const uint64_t lookupOff = alignUp(moduleDescOff + moduleDescSize, 8);
    const uint64_t lookupSize = emitted.lookupTable.size() * sizeof(GuestToA64Entry);
    const uint64_t importSlotsOff = alignUp(lookupOff + lookupSize, 8);
    const uint64_t importSlotsSize = guestImportSlots.size() * sizeof(EmuxGuestImportSlot);
    const uint64_t exportSlotsOff = alignUp(importSlotsOff + importSlotsSize, 8);
    const uint64_t exportSlotsSize = guestExportSlots.size() * sizeof(EmuxGuestExportSlot);
    const uint64_t guestInitOff = alignUp(exportSlotsOff + exportSlotsSize, 8);
    const uint64_t guestInitSize = guestInitFuncs.size() * sizeof(uint32_t);
    const uint64_t guestDataOff = alignUp(guestInitOff + guestInitSize, 16);
    const uint64_t guestDataSize = sourceImage.flatImage.size();
    const uint64_t rwEnd = guestDataOff + guestDataSize;
    const uint64_t shstrOff = alignUp(rwEnd, 8);
    const uint64_t shdrOff = shstrOff + 8; // 1-byte "\0" .shstrtab padded to 8
    const uint64_t totalFileSize = shdrOff + 4 * sizeof(Elf64_Shdr);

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
    pushDyn(DT_RELA, relaOff);
    pushDyn(DT_RELASZ, relaBytes);
    pushDyn(DT_RELAENT, sizeof(Elf64_Rela));
    pushDyn(DT_INIT_ARRAY, initArrayOff);
    pushDyn(DT_INIT_ARRAYSZ, initArraySize);
    pushDyn(DT_FLAGS_1, DF_1_NOW);
    pushDyn(DT_NULL, 0);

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
    ehdr.e_shoff = shdrOff;
    ehdr.e_ehsize = sizeof(Elf64_Ehdr);
    ehdr.e_phentsize = sizeof(Elf64_Phdr);
    ehdr.e_phnum = kPhnum;
    ehdr.e_shentsize = sizeof(Elf64_Shdr);
    ehdr.e_shnum = 4;
    ehdr.e_shstrndx = 1;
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
    phdrs[1].p_filesz = rwEnd - rwOff;
    phdrs[1].p_memsz = rwEnd - rwOff;
    phdrs[1].p_align = kPageAlign;

    phdrs[2].p_type = PT_DYNAMIC;
    phdrs[2].p_flags = PF_R | PF_W;
    phdrs[2].p_offset = dynamicOff;
    phdrs[2].p_vaddr = dynamicOff;
    phdrs[2].p_paddr = dynamicOff;
    phdrs[2].p_filesz = dynEntries.size() * sizeof(Elf64_Dyn);
    phdrs[2].p_memsz = dynEntries.size() * sizeof(Elf64_Dyn);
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
        s.st_other = STV_DEFAULT;
        if (emitted.exports[i].isFunction) {
            s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
            s.st_shndx = 1;
            s.st_value = textOff + emitted.exports[i].a64Offset;
            s.st_size = A64Emitter::kTrampolineBytes;
        } else {
            s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
            s.st_shndx = 2;
            s.st_value = guestDataOff + (emitted.exports[i].guestVaddr - sourceImage.minVaddr);
            s.st_size = 4;
        }
    }
    for (size_t k = 0; k < A64Emitter::kGotCount; ++k) {
        Elf64_Sym& s = syms[shimSymStartIdx + k];
        s.st_name = symNameOffsets[shimSymStartIdx + k];
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        s.st_other = STV_DEFAULT;
        s.st_shndx = SHN_UNDEF;
        s.st_value = 0;
        s.st_size = 0;
    }

    std::memcpy(outBuf.data() + dynsymOff, syms.data(), dynsymBytes);
    std::memcpy(outBuf.data() + dynstrOff, dynstr.data(), dynstrBytes);

    // .rela.dyn
    std::vector<Elf64_Rela> relas;
    relas.reserve(kRelaCount);
    for (size_t k = 0; k < A64Emitter::kGotCount; ++k) {
        Elf64_Rela r{};
        r.r_offset = gotOff + k * sizeof(uint64_t);
        r.r_info = ELF64_R_INFO(shimSymStartIdx + k, R_AARCH64_GLOB_DAT);
        r.r_addend = 0;
        relas.push_back(r);
    }
    auto pushRel = [&](uint64_t ptrFieldOff, uint64_t targetOff) {
        Elf64_Rela r{};
        r.r_offset = ptrFieldOff;
        r.r_info = ELF64_R_INFO(0, R_AARCH64_RELATIVE);
        r.r_addend = static_cast<Elf64_Sxword>(targetOff);
        relas.push_back(r);
    };
    pushRel(initArrayOff, textOff + emitted.moduleInitOffset);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, textBase), textOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, lookupTable), lookupOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, guestImage), guestDataOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, importSlots), importSlotsOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, exportSlots), exportSlotsOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, initFuncArray), guestInitOff);
    pushRel(moduleDescOff + offsetof(EmuxModuleDesc, dynstrBase), dynstrOff);
    std::memcpy(outBuf.data() + relaOff, relas.data(), relaBytes);

    // Patch .text ADRP + LDR/ADD sites before copying .text
    std::vector<uint8_t> patchedText = emitted.textBytes;
    for (const auto& ps : emitted.patchSites) {
        if (ps.textByteOffset + 8 > patchedText.size()) continue;
        uint64_t pcVaddr = textOff + ps.textByteOffset;
        uint32_t insn0 = 0xD503201Fu;
        uint32_t insn1 = 0xD503201Fu;
        if (ps.kind == TextPatchKind::GotLoadX16) {
            uint64_t target = gotOff + static_cast<uint64_t>(ps.index) * sizeof(uint64_t);
            insn0 = encodeAdrp(16, pcVaddr, target);
            insn1 = encodeLdr64PageOff(16, 16, target);
        } else if (ps.kind == TextPatchKind::ImportStrAddrX0) {
            uint64_t target = dynstrOff + usedImportStrOffsets[ps.index];
            insn0 = encodeAdrp(0, pcVaddr, target);
            insn1 = encodeAdd64PageOff(0, 0, target);
        } else if (ps.kind == TextPatchKind::ModuleDescAddrX0) {
            uint64_t target = moduleDescOff;
            insn0 = encodeAdrp(0, pcVaddr, target);
            insn1 = encodeAdd64PageOff(0, 0, target);
        }
        std::memcpy(patchedText.data() + ps.textByteOffset, &insn0, 4);
        std::memcpy(patchedText.data() + ps.textByteOffset + 4, &insn1, 4);
    }

    if (!patchedText.empty()) {
        std::memcpy(outBuf.data() + textOff, patchedText.data(), patchedText.size());
    }

    // Write RW sections
    std::memcpy(outBuf.data() + dynamicOff, dynEntries.data(), dynEntries.size() * sizeof(Elf64_Dyn));

    EmuxModuleDesc desc{};
    desc.magic = kEmuxModuleMagic;
    desc.textBase = textOff;
    desc.lookupTable = lookupOff;
    desc.lookupCount = emitted.lookupTable.size();
    desc.guestImage = guestDataOff;
    desc.guestImageSize = guestDataSize;
    desc.guestMinVaddr = sourceImage.minVaddr;
    desc.importSlots = importSlotsOff;
    desc.importSlotCount = guestImportSlots.size();
    desc.exportSlots = exportSlotsOff;
    desc.exportSlotCount = guestExportSlots.size();
    desc.initFuncArray = guestInitOff;
    desc.initFuncCount = guestInitFuncs.size();
    desc.dynstrBase = dynstrOff;
    desc.exidxVaddr = sourceImage.exidxVaddr;
    desc.exidxCount = sourceImage.exidxCount;
    std::memcpy(outBuf.data() + moduleDescOff, &desc, sizeof(desc));

    if (!emitted.lookupTable.empty()) {
        std::memcpy(outBuf.data() + lookupOff, emitted.lookupTable.data(), lookupSize);
    }
    if (!guestImportSlots.empty()) {
        std::memcpy(outBuf.data() + importSlotsOff, guestImportSlots.data(), importSlotsSize);
    }
    if (!guestExportSlots.empty()) {
        std::memcpy(outBuf.data() + exportSlotsOff, guestExportSlots.data(), exportSlotsSize);
    }
    if (!guestInitFuncs.empty()) {
        std::memcpy(outBuf.data() + guestInitOff, guestInitFuncs.data(), guestInitSize);
    }
    if (!sourceImage.flatImage.empty()) {
        std::memcpy(outBuf.data() + guestDataOff, sourceImage.flatImage.data(), guestDataSize);
    }

    // Section headers: [0] SHT_NULL, [1] .shstrtab, [2] .dynamic (sh_link=3), [3] .dynstr
    Elf64_Shdr shdrs[4]{};
    shdrs[1].sh_type = SHT_STRTAB;
    shdrs[1].sh_offset = shstrOff;
    shdrs[1].sh_size = 1;
    shdrs[1].sh_addralign = 1;

    shdrs[2].sh_type = SHT_DYNAMIC;
    shdrs[2].sh_flags = SHF_WRITE | SHF_ALLOC;
    shdrs[2].sh_addr = dynamicOff;
    shdrs[2].sh_offset = dynamicOff;
    shdrs[2].sh_size = dynEntries.size() * sizeof(Elf64_Dyn);
    shdrs[2].sh_link = 3; // .dynstr
    shdrs[2].sh_addralign = 8;
    shdrs[2].sh_entsize = sizeof(Elf64_Dyn);

    shdrs[3].sh_type = SHT_STRTAB;
    shdrs[3].sh_flags = SHF_ALLOC;
    shdrs[3].sh_addr = dynstrOff;
    shdrs[3].sh_offset = dynstrOff;
    shdrs[3].sh_size = dynstrBytes;
    shdrs[3].sh_addralign = 1;
    std::memcpy(outBuf.data() + shdrOff, shdrs, sizeof(shdrs));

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

bool Elf64Writer::writeStubSharedLibrary(
    const std::string& outputPath,
    const Elf32Image& sourceImage,
    uint32_t& outExportedCount,
    std::string& outError
) {
    outExportedCount = 0;

    std::vector<uint8_t> dynstr;
    auto addStr = [&](const std::string& s) -> uint32_t {
        uint32_t off = static_cast<uint32_t>(dynstr.size());
        dynstr.insert(dynstr.end(), s.begin(), s.end());
        dynstr.push_back('\0');
        return off;
    };
    addStr("");

    const std::vector<std::string> needed = {"libc.so", "liblog.so"};
    std::vector<uint32_t> neededOffsets;
    for (const auto& lib : needed) {
        neededOffsets.push_back(addStr(lib));
    }

    // Deduplicate exported function names from 32-bit .dynsym and guarantee JNI_OnLoad is present
    std::vector<std::string> symNames = {""};
    std::vector<uint32_t> symNameOffsets = {0};
    std::unordered_set<std::string> seen;
    bool hasJniOnLoad = false;

    for (const auto& exp : sourceImage.exports) {
        if (!exp.isFunction() || exp.name.empty()) continue;
        if (seen.insert(exp.name).second) {
            if (exp.name == "JNI_OnLoad") hasJniOnLoad = true;
            symNames.push_back(exp.name);
            symNameOffsets.push_back(addStr(exp.name));
        }
    }
    if (!hasJniOnLoad) {
        symNames.emplace_back("JNI_OnLoad");
        symNameOffsets.push_back(addStr("JNI_OnLoad"));
    }

    outExportedCount = static_cast<uint32_t>(symNames.size() - 1);

    std::vector<uint32_t> hashTable = buildSysvHash(symNames);
    const size_t hashBytes = hashTable.size() * sizeof(uint32_t);
    const size_t dynsymBytes = symNames.size() * sizeof(Elf64_Sym);
    const size_t dynstrBytes = dynstr.size();

    // Minimal AArch64 .text (32 bytes):
    //   [0x00..0x0F] JNI_OnLoad stub: MOVZ W0, #6; MOVK W0, #1, LSL #16; RET; NOP  (returns JNI_VERSION_1_6 = 0x10006)
    //   [0x10..0x1F] Neutral stub:    MOVZ W0, #0; RET; NOP; NOP                   (returns 0 / JNI_FALSE / NULL)
    const uint32_t stubCode[8] = {
        0x528000C0u, 0x72A00020u, 0xD65F03C0u, 0xD503201Fu,
        0x52800000u, 0xD65F03C0u, 0xD503201Fu, 0xD503201Fu
    };
    const uint64_t textSize = sizeof(stubCode);

    constexpr uint16_t kPhnum = 4;
    const uint64_t phdrOff = sizeof(Elf64_Ehdr);
    const uint64_t hashOff = alignUp(phdrOff + kPhnum * sizeof(Elf64_Phdr), 8);
    const uint64_t dynsymOff = alignUp(hashOff + hashBytes, 8);
    const uint64_t dynstrOff = dynsymOff + dynsymBytes;
    const uint64_t textOff = alignUp(dynstrOff + dynstrBytes, 16);
    const uint64_t rxEnd = textOff + textSize;

    const uint64_t rwOff = alignUp(rxEnd, kPageAlign);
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
    pushDyn(DT_NULL, 0);

    const uint64_t dynamicSize = dynEntries.size() * sizeof(Elf64_Dyn);
    const uint64_t rwEnd = dynamicOff + dynamicSize;
    const uint64_t shstrOff = alignUp(rwEnd, 8);
    const uint64_t shdrOff = shstrOff + 8;
    const uint64_t totalFileSize = shdrOff + 4 * sizeof(Elf64_Shdr);

    std::vector<uint8_t> outBuf(totalFileSize, 0);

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
    ehdr.e_shoff = shdrOff;
    ehdr.e_ehsize = sizeof(Elf64_Ehdr);
    ehdr.e_phentsize = sizeof(Elf64_Phdr);
    ehdr.e_phnum = kPhnum;
    ehdr.e_shentsize = sizeof(Elf64_Shdr);
    ehdr.e_shnum = 4;
    ehdr.e_shstrndx = 1;
    std::memcpy(outBuf.data(), &ehdr, sizeof(ehdr));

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
    phdrs[1].p_vaddr = rwOff;
    phdrs[1].p_paddr = rwOff;
    phdrs[1].p_filesz = rwEnd - rwOff;
    phdrs[1].p_memsz = rwEnd - rwOff;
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

    std::vector<Elf64_Sym> syms(symNames.size());
    std::memset(syms.data(), 0, syms.size() * sizeof(Elf64_Sym));
    for (size_t i = 1; i < symNames.size(); ++i) {
        Elf64_Sym& s = syms[i];
        s.st_name = symNameOffsets[i];
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        s.st_other = STV_DEFAULT;
        s.st_shndx = 1;
        s.st_value = (symNames[i] == "JNI_OnLoad") ? textOff : (textOff + 16ULL);
        s.st_size = 16;
    }

    std::memcpy(outBuf.data() + dynsymOff, syms.data(), dynsymBytes);
    std::memcpy(outBuf.data() + dynstrOff, dynstr.data(), dynstrBytes);
    std::memcpy(outBuf.data() + textOff, stubCode, textSize);
    std::memcpy(outBuf.data() + dynamicOff, dynEntries.data(), dynamicSize);

    Elf64_Shdr shdrs[4]{};
    shdrs[1].sh_type = SHT_STRTAB;
    shdrs[1].sh_offset = shstrOff;
    shdrs[1].sh_size = 1;
    shdrs[1].sh_addralign = 1;

    shdrs[2].sh_type = SHT_DYNAMIC;
    shdrs[2].sh_flags = SHF_WRITE | SHF_ALLOC;
    shdrs[2].sh_addr = dynamicOff;
    shdrs[2].sh_offset = dynamicOff;
    shdrs[2].sh_size = dynamicSize;
    shdrs[2].sh_link = 3;
    shdrs[2].sh_addralign = 8;
    shdrs[2].sh_entsize = sizeof(Elf64_Dyn);

    shdrs[3].sh_type = SHT_STRTAB;
    shdrs[3].sh_flags = SHF_ALLOC;
    shdrs[3].sh_addr = dynstrOff;
    shdrs[3].sh_offset = dynstrOff;
    shdrs[3].sh_size = dynstrBytes;
    shdrs[3].sh_addralign = 1;
    std::memcpy(outBuf.data() + shdrOff, shdrs, sizeof(shdrs));

    std::ofstream ofs(outputPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        outError = "Cannot open stub ELF64 file for writing: " + outputPath;
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(outBuf.data()), static_cast<std::streamsize>(outBuf.size()));
    if (!ofs.good()) {
        outError = "Failed while writing stub ELF64 file: " + outputPath;
        return false;
    }
    return true;
}

} // namespace emux::recompiler
