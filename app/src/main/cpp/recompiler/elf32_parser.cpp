#include "elf32_parser.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>

namespace emux::recompiler {

namespace {
constexpr uint32_t kArmRelNone = 0;
constexpr uint32_t kArmRelAbs32 = 2;
constexpr uint32_t kArmRelGlobDat = 21;
constexpr uint32_t kArmRelJumpSlot = 22;
constexpr uint32_t kArmRelRelative = 23;
} // namespace

bool Elf32Image::readU32(uint32_t vaddr, uint32_t& out) const {
    const uint8_t* p = ptrAt(vaddr, 4);
    if (!p) return false;
    std::memcpy(&out, p, 4);
    return true;
}

bool Elf32Image::readU16(uint32_t vaddr, uint16_t& out) const {
    const uint8_t* p = ptrAt(vaddr, 2);
    if (!p) return false;
    std::memcpy(&out, p, 2);
    return true;
}

const uint8_t* Elf32Image::ptrAt(uint32_t vaddr, size_t len) const {
    if (vaddr < minVaddr || vaddr >= maxVaddr) return nullptr;
    uint64_t off = static_cast<uint64_t>(vaddr - minVaddr);
    if (off + len > flatImage.size()) return nullptr;
    return flatImage.data() + off;
}

const char* Elf32Parser::readDynString(const Elf32Image& img, uint32_t strtabVaddr, uint32_t strsz, uint32_t offset) const {
    if (strtabVaddr == 0 || offset >= strsz) return "";
    const uint8_t* p = img.ptrAt(strtabVaddr + offset, 1);
    if (!p) return "";
    return reinterpret_cast<const char*>(p);
}

bool Elf32Parser::parseFile(const std::string& filePath, Elf32Image& outImage, std::string& outError) {
    std::ifstream ifs(filePath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        outError = "Cannot open ELF file: " + filePath;
        return false;
    }
    const auto fileSize = ifs.tellg();
    if (fileSize <= 0) {
        outError = "ELF file is empty: " + filePath;
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(fileSize));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), fileSize)) {
        outError = "Failed to read ELF file: " + filePath;
        return false;
    }
    return parseMemory(buf.data(), buf.size(), filePath, outImage, outError);
}

bool Elf32Parser::parseMemory(const uint8_t* data, size_t size, const std::string& name, Elf32Image& outImage, std::string& outError) {
    outImage = Elf32Image{};
    outImage.path = name;

    if (!data || size < sizeof(Elf32_Ehdr)) {
        outError = "Buffer too small for ELF32 header";
        return false;
    }

    Elf32_Ehdr ehdr{};
    std::memcpy(&ehdr, data, sizeof(Elf32_Ehdr));

    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0) {
        outError = "Invalid ELF magic";
        return false;
    }
    if (ehdr.e_ident[EI_CLASS] != ELFCLASS32) {
        outError = "Not a 32-bit ELF (EI_CLASS != ELFCLASS32)";
        return false;
    }
    if (ehdr.e_ident[EI_DATA] != ELFDATA2LSB) {
        outError = "Unsupported endianness (expected little-endian)";
        return false;
    }
    if (ehdr.e_machine != EM_ARM) {
        outError = "Unsupported architecture (expected EM_ARM=40, got " + std::to_string(ehdr.e_machine) + ")";
        return false;
    }

    outImage.machine = ehdr.e_machine;
    outImage.type = ehdr.e_type;
    outImage.entryPoint = ehdr.e_entry;

    if (ehdr.e_phoff == 0 || ehdr.e_phnum == 0 ||
        static_cast<uint64_t>(ehdr.e_phoff) + static_cast<uint64_t>(ehdr.e_phnum) * sizeof(Elf32_Phdr) > size) {
        outError = "Invalid program header table";
        return false;
    }

    std::vector<Elf32_Phdr> phdrs(ehdr.e_phnum);
    std::memcpy(phdrs.data(), data + ehdr.e_phoff, ehdr.e_phnum * sizeof(Elf32_Phdr));

    uint32_t minV = std::numeric_limits<uint32_t>::max();
    uint32_t maxV = 0;
    const Elf32_Phdr* dynPhdr = nullptr;

    for (const auto& ph : phdrs) {
        if (ph.p_type == PT_LOAD) {
            if (ph.p_memsz == 0) continue;
            if (static_cast<uint64_t>(ph.p_offset) + ph.p_filesz > size) {
                outError = "PT_LOAD segment exceeds file size";
                return false;
            }
            Elf32LoadSegment seg{};
            seg.vaddr = ph.p_vaddr;
            seg.memsz = ph.p_memsz;
            seg.filesz = ph.p_filesz;
            seg.offset = ph.p_offset;
            seg.flags = ph.p_flags;
            seg.align = ph.p_align ? ph.p_align : 0x1000;
            outImage.segments.push_back(seg);

            minV = std::min(minV, ph.p_vaddr);
            uint64_t segEnd = static_cast<uint64_t>(ph.p_vaddr) + ph.p_memsz;
            if (segEnd > 0xFFFFFFFFULL) {
                outError = "PT_LOAD segment overflows 32-bit address space";
                return false;
            }
            maxV = std::max(maxV, static_cast<uint32_t>(segEnd));

            if (ph.p_flags & PF_X) {
                outImage.codeRanges.push_back({ph.p_vaddr, static_cast<uint32_t>(ph.p_vaddr + ph.p_filesz)});
            }
        } else if (ph.p_type == PT_DYNAMIC) {
            dynPhdr = &ph;
        }
    }

    if (outImage.segments.empty() || maxV <= minV) {
        outError = "No loadable PT_LOAD segments found";
        return false;
    }

    // Align minV down to 4KB page
    minV &= ~0xFFFu;
    maxV = (maxV + 0xFFFu) & ~0xFFFu;
    if (maxV - minV > 512u * 1024u * 1024u) {
        outError = "ELF virtual memory span exceeds 512MB safety limit";
        return false;
    }

    outImage.minVaddr = minV;
    outImage.maxVaddr = maxV;
    outImage.flatImage.assign(maxV - minV, 0);

    for (const auto& seg : outImage.segments) {
        if (seg.filesz > 0) {
            std::memcpy(outImage.flatImage.data() + (seg.vaddr - minV), data + seg.offset, seg.filesz);
        }
    }

    // Check section headers for .text / .plt bounds if present (more precise than whole PF_X segment)
    if (ehdr.e_shoff != 0 && ehdr.e_shnum > 0 &&
        static_cast<uint64_t>(ehdr.e_shoff) + static_cast<uint64_t>(ehdr.e_shnum) * sizeof(Elf32_Shdr) <= size) {
        std::vector<Elf32_Shdr> shdrs(ehdr.e_shnum);
        std::memcpy(shdrs.data(), data + ehdr.e_shoff, ehdr.e_shnum * sizeof(Elf32_Shdr));

        std::vector<Elf32Image::CodeRange> sectionCodeRanges;
        if (ehdr.e_shstrndx < ehdr.e_shnum) {
            const auto& shstr = shdrs[ehdr.e_shstrndx];
            if (static_cast<uint64_t>(shstr.sh_offset) + shstr.sh_size <= size) {
                const char* shNames = reinterpret_cast<const char*>(data + shstr.sh_offset);
                for (const auto& sh : shdrs) {
                    if ((sh.sh_flags & SHF_EXECINSTR) && sh.sh_size > 0 && sh.sh_addr >= minV && sh.sh_addr < maxV) {
                        std::string sname = (sh.sh_name < shstr.sh_size) ? (shNames + sh.sh_name) : "";
                        if (sname == ".text" || sname == ".init" || sname == ".fini") {
                            sectionCodeRanges.push_back({sh.sh_addr, sh.sh_addr + sh.sh_size});
                        }
                    }
                }
            }
        }
        if (!sectionCodeRanges.empty()) {
            outImage.codeRanges = std::move(sectionCodeRanges);
        }
    }

    // Parse PT_DYNAMIC
    if (dynPhdr && dynPhdr->p_vaddr >= minV && dynPhdr->p_memsz >= sizeof(Elf32_Dyn)) {
        uint32_t dynVaddr = dynPhdr->p_vaddr;
        uint32_t count = dynPhdr->p_filesz / sizeof(Elf32_Dyn);

        uint32_t strtab = 0, strsz = 0, symtab = 0, syment = sizeof(Elf32_Sym);
        uint32_t rel = 0, relsz = 0, relent = sizeof(Elf32_Rel);
        uint32_t jmprel = 0, pltrelsz = 0;
        uint32_t hashVaddr = 0, gnuHashVaddr = 0;
        uint32_t initArrayVaddr = 0, initArraySz = 0;
        uint32_t finiArrayVaddr = 0, finiArraySz = 0;
        std::vector<uint32_t> neededOffsets;

        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* dp = outImage.ptrAt(dynVaddr + i * sizeof(Elf32_Dyn), sizeof(Elf32_Dyn));
            if (!dp) break;
            Elf32_Dyn dyn{};
            std::memcpy(&dyn, dp, sizeof(Elf32_Dyn));
            if (dyn.d_tag == DT_NULL) break;

            switch (dyn.d_tag) {
                case DT_NEEDED: neededOffsets.push_back(dyn.d_un.d_val); break;
                case DT_STRTAB: strtab = dyn.d_un.d_ptr; break;
                case DT_STRSZ: strsz = dyn.d_un.d_val; break;
                case DT_SYMTAB: symtab = dyn.d_un.d_ptr; break;
                case DT_SYMENT: syment = dyn.d_un.d_val ? dyn.d_un.d_val : sizeof(Elf32_Sym); break;
                case DT_REL: rel = dyn.d_un.d_ptr; break;
                case DT_RELSZ: relsz = dyn.d_un.d_val; break;
                case DT_RELENT: relent = dyn.d_un.d_val ? dyn.d_un.d_val : sizeof(Elf32_Rel); break;
                case DT_JMPREL: jmprel = dyn.d_un.d_ptr; break;
                case DT_PLTRELSZ: pltrelsz = dyn.d_un.d_val; break;
                case DT_HASH: hashVaddr = dyn.d_un.d_ptr; break;
                case DT_GNU_HASH: gnuHashVaddr = dyn.d_un.d_ptr; break;
                case DT_INIT: outImage.initFunc = dyn.d_un.d_ptr; break;
                case DT_INIT_ARRAY: initArrayVaddr = dyn.d_un.d_ptr; break;
                case DT_INIT_ARRAYSZ: initArraySz = dyn.d_un.d_val; break;
                case DT_FINI: outImage.finiFunc = dyn.d_un.d_ptr; break;
                case DT_FINI_ARRAY: finiArrayVaddr = dyn.d_un.d_ptr; break;
                case DT_FINI_ARRAYSZ: finiArraySz = dyn.d_un.d_val; break;
                default: break;
            }
        }

        for (uint32_t off : neededOffsets) {
            const char* lib = readDynString(outImage, strtab, strsz, off);
            if (lib && lib[0] != '\0') {
                outImage.neededLibs.emplace_back(lib);
            }
        }

        if (initArrayVaddr && initArraySz >= 4) {
            for (uint32_t off = 0; off + 4 <= initArraySz; off += 4) {
                uint32_t fn = 0;
                if (outImage.readU32(initArrayVaddr + off, fn) && fn != 0 && fn != 0xFFFFFFFFu) {
                    outImage.initArray.push_back(fn);
                }
            }
        }
        if (finiArrayVaddr && finiArraySz >= 4) {
            for (uint32_t off = 0; off + 4 <= finiArraySz; off += 4) {
                uint32_t fn = 0;
                if (outImage.readU32(finiArrayVaddr + off, fn) && fn != 0 && fn != 0xFFFFFFFFu) {
                    outImage.finiArray.push_back(fn);
                }
            }
        }

        // Determine dynsym count
        uint32_t symCount = 0;
        if (hashVaddr) {
            uint32_t nchain = 0;
            if (outImage.readU32(hashVaddr + 4, nchain)) {
                symCount = nchain;
            }
        }
        if (symCount == 0 && strtab > symtab && syment > 0) {
            symCount = (strtab - symtab) / syment;
        }
        if (symCount > 200000) symCount = 200000;

        std::vector<Elf32SymbolInfo> allDynsyms;
        if (symtab && syment >= sizeof(Elf32_Sym)) {
            allDynsyms.reserve(symCount);
            for (uint32_t i = 0; i < symCount; ++i) {
                const uint8_t* sp = outImage.ptrAt(symtab + i * syment, sizeof(Elf32_Sym));
                if (!sp) break;
                Elf32_Sym sym{};
                std::memcpy(&sym, sp, sizeof(Elf32_Sym));

                Elf32SymbolInfo info{};
                info.name = readDynString(outImage, strtab, strsz, sym.st_name);
                info.value = sym.st_value;
                info.size = sym.st_size;
                info.type = ELF32_ST_TYPE(sym.st_info);
                info.bind = ELF32_ST_BIND(sym.st_info);
                info.shndx = sym.st_shndx;
                info.symIndex = i;
                allDynsyms.push_back(info);

                if (!info.name.empty()) {
                    if (info.shndx == SHN_UNDEF) {
                        outImage.imports.push_back(info);
                    } else if (info.bind != STB_LOCAL && info.value != 0) {
                        outImage.exports.push_back(info);
                    }
                }
            }
        }

        auto parseRelTable = [&](uint32_t tableVaddr, uint32_t tableSz) {
            if (!tableVaddr || tableSz < sizeof(Elf32_Rel)) return;
            uint32_t n = tableSz / relent;
            for (uint32_t i = 0; i < n; ++i) {
                const uint8_t* rp = outImage.ptrAt(tableVaddr + i * relent, sizeof(Elf32_Rel));
                if (!rp) break;
                Elf32_Rel r{};
                std::memcpy(&r, rp, sizeof(Elf32_Rel));

                Elf32RelocInfo ri{};
                ri.offset = r.r_offset;
                ri.type = ELF32_R_TYPE(r.r_info);
                ri.symIndex = ELF32_R_SYM(r.r_info);
                if (ri.symIndex < allDynsyms.size()) {
                    ri.symName = allDynsyms[ri.symIndex].name;
                }
                if ((ri.type == kArmRelGlobDat || ri.type == kArmRelJumpSlot || ri.type == kArmRelAbs32) &&
                    !ri.symName.empty()) {
                    outImage.importSlotMap[ri.offset] = ri.symName;
                }
                if (ri.type != kArmRelNone) {
                    outImage.relocations.push_back(std::move(ri));
                }
            }
        };

        parseRelTable(rel, relsz);
        parseRelTable(jmprel, pltrelsz);
        (void)gnuHashVaddr;
    }

    return true;
}

} // namespace emux::recompiler
