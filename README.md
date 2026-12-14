# Emux32 — Android 32-bit to 64-bit APK Recompiler (`armeabi-v7a` → `arm64-v8a`)

[![Download Latest APK](https://img.shields.io/badge/Download%20APK-Latest%20(ARM64)-brightgreen?style=for-the-badge&logo=android)](https://github.com/Step0491/Emux32/releases/download/latest/Emux32-app-debug.apk)
[![Build Status](https://img.shields.io/badge/CI%2FCD-Auto--Release%20Passing-success?style=for-the-badge&logo=githubactions)](https://github.com/Step0491/Emux32/actions)
[![Host ABI](https://img.shields.io/badge/Recompiler-ARM64--v8a-blue?style=for-the-badge)](https://github.com/Step0491/Emux32)
[![Target Conversion](https://img.shields.io/badge/Output-Standalone%20ARM64%20APK-orange?style=for-the-badge)](https://github.com/Step0491/Emux32)

**Emux32** è un'applicazione Android nativa a 64-bit (`arm64-v8a`) progettata per **ricompilare staticamente** APK Android a 32-bit (`armeabi-v7a` / `armeabi`) in **APK standalone a 64-bit (`arm64-v8a`)**, installabili ed eseguibili su dispositivi moderni privi di supporto hardware AArch32 EL0 (Snapdragon 8 Gen 2/3, Tensor G3/G4, Dimensity 9200/9300, ecc.).

---

## 🔄 Com'era Prima vs Com'è Ora

| Aspetto | Prima (Emulatore Runtime DBT) | Ora (Ricompilatore Statico APK 32→64) |
| :--- | :--- | :--- |
| **Approccio** | Emulava il gioco a 32-bit *dentro* il processo di Emux32 a runtime (`GamePlayerScreen`) | Converte gli `.so` `armeabi-v7a` in `arm64-v8a` e genera un **nuovo APK 64-bit standalone** firmato |
| **Motore CPU** | `Dynarmic` + wrapper `Unicorn` (`unicorn_impl.cpp`) + `externals/dynarmic` + Boost (~migliaia di file) | **Ricompilatore AOT C++20 leggero** (`Elf32Parser` + `Arm32Decoder` + `A64Emitter` + `Elf64Writer`) |
| **Sottosistemi virtualizzati** | Virtualizzazione completa pesante (`gles_virtualizer`, `audio_thunker`, `syscall_thunker`, `vfs_zip`, `guest_proc_fs`, `guest_memory`, `tb_cache`, `pvrtc_decompress`) | Rimossi: l'APK ricompilato usa **direttamente** Activity, DEX, Surface, OpenGL ES, Audio, Asset e OBB nativi di Android |
| **Runtime nell'APK target** | Host Emux32 (`NativeEngine`) | Micro-shim nativo `libemux_shim.so` (`arm64-v8a`) iniettato dentro l'APK di output |
| **Compatibilità SDK / Android 14+** | Dipendeva dal container host | **Patcher AXML binario** (`targetSdkVersion < 26 → 26`, `minSdkVersion < 21 → 21`, `extractNativeLibs=true`) |
| **Gestione File & Output** | Scansione fissa cartella giochi + avvio diretto | **File Picker (`+` OpenDocument)** + cartella `Emux32/apk`, salvataggio in `Emux32/output/` + **Save As** (`CreateDocument`), **Install** e **Share** |

---

## 🏛️ Architettura Attuale

```text
  APK 32-bit (.apk)
         │
         ├──► [1] ApkRecompilerPipeline (Kotlin)
         │         • Ispezione ABI e motore (Unity Mono / IL2CPP, Unreal, Native C++)
         │         • Estrazione .so da lib/armeabi-v7a/ (o lib/armeabi/)
         │         • Rimozione lib/armeabi-v7a, lib/armeabi, lib/x86*, vecchie firme META-INF
         │
         ├──► [2] NativeRecompiler (libemux_recompiler.so - C++20)
         │         • Elf32Parser   : parsing PT_LOAD/PT_DYNAMIC, .plt, reloc, rebase guestBias
         │         • Arm32Decoder  : ARM32 (A32) + Thumb/Thumb-2 (T16/T32) + IT/TBB/LDRD + VFP + NEON
         │         • A64Emitter    : traduzione AArch64, arena X28, stack W19, trampoline JNI/JavaVM
         │         • Elf64Writer   : ELF64 (EM_AARCH64, p_align=16KB), .rela.dyn GOT, DT_INIT_ARRAY
         │
         ├──► [3] Iniezione Runtime Shim (lib/arm64-v8a/libemux_shim.so)
         │         • Arena guest 512 MB (X28), heap 32-bit, stack per-thread (W19)
         │         • Vtable JNIEnv32 & JavaVM32 + Handle Map JNI 32-bit + RegisterNatives
         │         • Bridge pthread (mutex/cond/TLS a 4 byte), FILE* tokens, printf variadiche
         │         • Cross-module dlopen/dlsym & traduttore JIT al volo per libmono.so
         │
         └──► [4] AxmlManifestPatcher + ZIP Alignment + ApkSignerHelper
                   • Patch targetSdkVersion/minSdkVersion/extractNativeLibs in AndroidManifest.xml
                   • Allineamento exact-offset (4096B per .so STORED, 4B per resources.arsc)
                   • Firma APK v1 / v2 / v3 (Google apksig + RSA-2048 PKCS12)
```

---

## 🧠 Mappa di Memoria e Modello ABI (`libemux_shim.so`)

Per evitare il troncamento dei puntatori a 64-bit nelle struct C/C++ compilate a 32-bit, tutti i moduli `.so` ricompilati condividono un'arena dedicata da **512 MB** indirizzata tramite il registro riservato **`X28`** e lo stack guest **`W19`**:

| Intervallo Indirizzi Guest (32-bit) | Utilizzo |
| :--- | :--- |
| `0x01000000 .. 0x14000000` | Segmenti `PT_LOAD` delle librerie `.so` ricollocate con `guestBias` progressivo non sovrapposto |
| `0x14000000 .. 0x1B800000` | Heap 32-bit dedicato (`malloc`, `calloc`, `realloc`, `free`, `operator new/delete`) |
| `0x1B800000 .. 0x1C000000` | Strutture e vtable `JNIEnv32` (240 slot) e `JavaVM32` (16 slot) |
| `0x1C000000 .. 0x1E000000` | Stack per-thread guest (`W19`, 2 MB per thread) |
| `0x1E000000 .. 0x1E400000` | Token sintetici per import `.plt` / `.got.plt` |
| `0x1E400000 .. 0x1EC00000` | Token vtable `JNIEnv32` e `JavaVM32` |
| `0x1F000000 .. 0x1F400000` | Handle token per `dlopen` e `FILE*` (`fopen`/`fread`/`fwrite`/`fclose`) |
| `0x1F400000 .. 0x20000000` | Handle token JNI a 32-bit per `jobject`, `jclass`, `jmethodID`, `jfieldID` |

---

## 📂 Struttura Principale del Codice

- **Motore di Ricompilazione (`app/src/main/cpp/recompiler/`)**:
  - `elf32_parser.h` / `elf32_parser.cpp` — Parsing ELF32, rebase `guestBias`, rilevamento `.plt`, applicazione `R_ARM_RELATIVE`.
  - `arm32_decoder.h` / `arm32_decoder.cpp` — Decoder ARM32, Thumb-16, Thumb-2 (`IT`, `TBB`/`TBH`, `LDRD`/`STRD`, bitfield), VFP (`F32`/`F64`) e NEON vettoriale (`VADD`/`VSUB`/`VMUL`/`VLD1`/`VST1`).
  - `a64_emitter.h` / `a64_emitter.cpp` — Generatore codice AArch64 con indirizzamento `[X28, W_rn, UXTW]`, trampoline per export (`JNI_OnLoad`, `Java_*`), risoluzioni `.plt` e lookup table.
  - `elf64_writer.h` / `elf64_writer.cpp` — Scrittore ELF64 (`EM_AARCH64`, allineamento pagina 16 KB, `.rela.dyn` GOT, `DT_INIT_ARRAY`, tabella export/import).
  - `emux_module_desc.h` — Descrittore condiviso tra ELF64 e shim runtime.
  - `recompiler_jni.cpp` — Interfaccia JNI verso Kotlin (`NativeRecompiler`).
- **Shim Runtime (`app/src/main/cpp/shim/`)**:
  - `emux_shim.cpp` — Arena `X28`, `JNIEnv32`/`JavaVM32`, `pthread` bridge, `FILE*` tokens, marshaling 10 argomenti/variadiche, cross-module `dlopen`/`dlsym`, e traduttore JIT runtime (`PROT_EXEC`/`cacheflush` per `libmono.so`).
- **Pipeline APK & UI (`app/src/main/java/com/emux/translator/`)**:
  - `recompiler/ApkRecompilerPipeline.kt` — Ispezione, ricompilazione `.so`, supporto override nativi in `Emux32/shims/arm64-v8a/`, impacchettamento ZIP allineato.
  - `recompiler/AxmlManifestPatcher.kt` — Patcher binario di `AndroidManifest.xml` (bypass blocco SDK `< 23` su Android 14+).
  - `recompiler/ApkSignerHelper.kt` — Generazione keystore PKCS12 e firma v1/v2/v3 con `apksig`.
  - `ui/grid/EmuxGridScreen.kt`, `ui/recompiler/RecompilerDialog.kt`, `MainActivity.kt` — Selezione APK da cartella o file manager, avanzamento live, salvataggio default o **Save As**, **Install** e **Share**.

---

## 📲 Utilizzo su Android

1. Apri **Emux32 Recompiler**.
2. Tocca **`+` (Pick 32-bit APK)** per scegliere un APK dal file manager (oppure copia gli APK in `/sdcard/Emux32/apk/`).
3. Avvia **Recompile to 64-bit (ARM64)**:
   - L'APK firmato viene salvato di default in `Emux32/output/<nome>_arm64.apk`.
   - Puoi toccare **Install**, **Save As** (per scegliere una cartella personalizzata) o **Share APK**.
4. Se il gioco usa file **OBB**, copia i relativi `.obb` in `/sdcard/Android/obb/<package_name>/` prima di avviare l'app installata.
5. *(Opzionale)* Se possiedi già una libreria nativa `arm64-v8a` (es. un `libmono.so` compatibile), puoi inserirla in `Emux32/shims/arm64-v8a/<nome>.so` e la pipeline la userà automaticamente.

---

## 🛠️ Pipeline CI/CD (GitHub Actions)

Ad ogni `push` su `main`, il workflow `.github/workflows/build-apk.yml` compila automaticamente NDK Clang C++20 + Gradle Kotlin Compose e pubblica `Emux32-app-debug.apk` nella release `latest` (supportata dall'updater in-app).
