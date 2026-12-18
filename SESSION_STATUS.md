# Emux32 — Resoconto Sessione e Stato Lavori

**Ultimo aggiornamento**: 19/12/2026 (fix anti-tamper Muzhiwan `PopUtils.xiaozemaliya`, `setFlags` su `A64Emitter`, `TEQ`, `pcBase`)  
**Repository**: `https://github.com/Step0491/Emux32.git`  
**Regole di progetto**: vedi `agent.md`

---

## 1. Stato Architettura e Correzioni Applicate

### Refactoring completo (Ricompilatore Statico AOT APK 32→64 bit)
- `libemux_recompiler.so` (C++20): `Elf32Parser`, `Arm32Decoder` (ARM32/Thumb-16/Thumb-2, `MOVW/MOVT`, `IT`, `TBB`/`TBH`, `LDRD`/`STRD`, VFP/NEON), `A64Emitter`, `Elf64Writer`.
- `libemux_shim.so`: arena guest 512 MB su `X28`, heap 32-bit, stack per-thread `W19`, vtable `JNIEnv32`/`JavaVM32`, `RegisterNatives` dinamici, `pthread`/`FILE*`, `dlopen`/`dlsym` scoped per target `.so` (`808bf29`), traduttore JIT runtime per `libmono.so`.

### Batch Fix Android 17 / ColorOS 17 & Pre-OpenGL (18/12/2026)
1. **16 KB Page Size Compliance (Android 15/16/17)**: aggiunto `-Wl,-z,max-page-size=16384` in `app/src/main/cpp/CMakeLists.txt` su `emux_shim` ed `emux_recompiler` (oltre a `kPageAlign = 0x4000` già presente in `Elf64Writer` e allineamento ZIP 16 KB in `ApkRecompilerPipeline.kt`).
2. **Versioning CI Monotonico**: `versionCode = 100 + GITHUB_RUN_NUMBER` in `app/build.gradle.kts` e `.github/workflows/build-apk.yml` per aggiornamenti in-app senza conflitti di downgrade.
3. **Export globali `STT_OBJECT` / `STT_NOTYPE`**: `A64Emitter::emitFromElf32` ed `Elf64Writer::writeSharedLibrary` ora esportano anche i simboli dati globali (es. `_MotionEvent_getAxisValue`, `_MotionEvent_getButtonState`, `_MotionEvent_getToolType` da `libmain.so` e 36 simboli dati `mono_*` da `libmono.so`), evitando che i GOT cross-module ricevano token import fittizi `0x1E00xxxx`.
4. **Marshaling `Java_*` su `X2..X7` + Log diagnostici**: `emitExportTrampoline` ora invoca `emux_shim_marshal_export_args` prima dello spill di `W4..W7` sullo stack guest; `emux_shim_marshal_export_args(kind=2)` rileva e converte automaticamente in handle 32-bit (`0x1F400xxx`) tutti i puntatori JNI host a 64-bit (TBI/MTE-safe) passati in `X2..X7` (risolve i troncamenti su `MzwLib_call(Context)`, `UnityPlayer.initJni(Context)`, `UnityPlayer.nativeRecreateGfxState(int, Surface)`). Aggiunti log di ingresso/uscita su `JNI_OnLoad`, `eglCreateWindowSurface`, `eglCreateContext`, `eglMakeCurrent` e primi 3 frame `eglSwapBuffers`.
5. **16 Wrapper ABI `EGL` & `GLESv1_CM`**: aggiunti in `emux_shim.cpp` i wrapper espliciti per `eglGetCurrentContext`, `eglGetCurrentSurface`, `eglGetError`, `eglSwapInterval`, `glAlphaFunc`, `glColor4f`, `glFogf`, `glFogfv`, `glLightModelf`, `glLightf`, `glLightfv`, `glLoadMatrixf`, `glMaterialf`, `glMaterialfv`, `glTexEnvf`, `glTexEnvfv`.
6. **Promozione `assets/libs/armeabi-v7a/*.so` → `lib/arm64-v8a/` (Blood & Glory)**: `ApkRecompilerPipeline.kt` rileva quando `lib/armeabi-v7a/` contiene un piccolo proxy ELF32 (`libunity_proxy.so` 56 KB / `libmono_proxy.so` 98 KB) e promuove direttamente i binari reali da `assets/libs/armeabi-v7a/` (`libunity.so` 6.3 MB / `libmono.so` 3.7 MB) dentro `lib/arm64-v8a/`, eliminando il caricamento custom W^X/SELinux.
7. **Stub 64-bit automatici per SDK morti/legacy**: aggiunto `Elf64Writer::writeStubSharedLibrary` + `NativeRecompiler.generateStubSharedLibrary` per sostituire automaticamente `libmzwinject.so` (evita crash e blocco Android 14+/17 `Writable dex file` su `mzw.dat`), `libgwallet.so`, `libIAP.so`, `libiapamazon.so`, `libAmazonIapV2Bridge.so`, `libflurry*.so`, `libtapjoy*.so` con `.so` 64-bit 16KB-aligned puliti che esportano tutte le firme originali (`JNI_OnLoad` → `JNI_VERSION_1_6`, altri simboli → `0`).

### Batch Fix Ricompilatore & Blood & Glory Anti-Tamper (19/12/2026)
8. **Patch Manifest `MzwActivity` (`c963678`) + Log `DT_INIT_ARRAY`**: `AxmlManifestPatcher.kt` riscrive lo string pool AXML (`com.muzhiwan.embed.MzwActivity` → `com.unity3d.player.UnityPlayerActivity`); `emux_shim.cpp` logga ogni costruttore `DT_INIT [i/N]`.
9. **Fix `TEQ` & `VLD1/VST1 D=1` (`3e05908`)**: `A32Op::Teq` aggiorna i flag `N`/`Z` tramite `EOR + ADDS WZR, W16, #0` (risolve il loop infinito dentro `__cxa_guard_release` al `DT_INIT [5/215]` di `libunity.so`); estesa la maschera `VLD1/VST1` a `0xFF900000` per `d16..d31`.
10. **Fix double-rebase `X28 + W28` su accessi PC-relative (`0fd77c2`)**: `emitComputeGuestAddr` accetta `pcBase` e lo materializza in `W16` quando `guestRn == 15` (risolve il `SIGSEGV SEGV_ACCERR` al `DT_INIT [15/215]` di `libunity.so`).
11. **Fix `insn.setFlags` in `A64Emitter`**: aggiunta propagazione `N`/`Z` (`ADDS WZR, Rd, #0`) su `MOVS`, `MVNS`, `ORRS`, `ORNS`, `EORS`, `BICS`, `MULS`, `MLAS`, `LSLS`, `LSRS`, `ASRS`, `RORS` sia nel percorso immediato sia registro.
12. **Neutralizzazione anti-tamper DEX `PopUtils.xiaozemaliya` (`DexPatcher.kt`)**: nuovo patcher DEX in-place agganciato a `ApkRecompilerPipeline.kt` che sostituisce la prima istruzione di `Lcom/muzhiwan/embed/sdk/PopUtils;->xiaozemaliya` con `return-void` (`0x000E`) e ricalcola SHA-1 e Adler32 del DEX, impedendo la chiamata a `System.exit(0)` dopo la rifirma dell'APK di Blood & Glory.

---

## 2. Procedura di Test su Android 17 (ColorOS 17)

1. Attendere il completamento del workflow GitHub Actions su `main` (`Build and Release Emux32 ARM64 APK`) e aggiornare **Emux32** dall'updater in-app (o dalla release `latest`).
2. Ricompilare gli APK 32-bit originali (**Card Wars** e **Blood & Glory**) tramite Emux32 e installare gli `*_arm64.apk` generati.
3. Posizionare i file esterni (su Android 17 / ColorOS 17 usare `adb push` se lo Scoped Storage blocca il file manager):
   - **Card Wars**: `main.92.com.turner.cardwars.obb` → `/sdcard/Android/obb/com.turner.cardwars/`
   - **Blood & Glory**: cartella `com.glu.gladiator` → `/sdcard/Android/data/com.glu.gladiator/`
4. Acquisire il Logcat completo dal lancio fino al primo frame OpenGL (o eventuale arresto):
   ```cmd
   adb logcat -c
   adb logcat -v time -s linker dlopen JNI AndroidRuntime:E EGL OpenGL Unity EmuxShim64 libc:F DEBUG:F
   ```

---

## 3. Verifiche Attese nei Log
- **Card Wars**: `JNI_OnLoad` di `libmain.so` completa senza `E/Unity: Unable to find main`, `libmono.so` + `libunity.so` caricati via `NativeLoader.load`, `eglCreateWindowSurface` → `eglMakeCurrent` → `eglSwapBuffers frame #1`.
- **Blood & Glory**: `libmzwinject.so` e `libgwallet.so` risolti come `[STUB]` senza crash `SEGV_ACCERR` né `Writable dex file`; `libmono.so` (3.7 MB) e `libunity.so` (6.3 MB) promossi direttamente in `lib/arm64-v8a/` e caricati senza proxy linker.
