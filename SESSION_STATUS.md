# Emux32 — Resoconto Sessione e Stato Lavori

**Ultimo commit di riferimento su `main`**: `ccfcde9` (15/12/2026)  
**Repository**: `https://github.com/Step0491/Emux32.git`

---

## 1. Dove siamo arrivati

### Refactoring completo (Emulatore → Ricompilatore Statico APK 32→64 bit)
- Rimossi `Dynarmic`, `Unicorn`, `GamePlayerScreen` e tutti i sottosistemi di emulazione runtime (`core/*`).
- Implementato ricompilatore C++20 statico (`libemux_recompiler.so`):
  - `Elf32Parser` (rebase `guestBias` per-`.so`, `.plt`, `R_ARM_RELATIVE`).
  - `Arm32Decoder` (ARM32, Thumb-16/Thumb-2, `IT`, `TBB`/`TBH`, `LDRD`/`STRD`, `PLD`/`PLI` → `NOP`, VFP F32/F64, NEON vettoriale).
  - `A64Emitter` (arena 512 MB su `X28`, stack guest `W19`, trampoline `JNI_OnLoad`/`Java_*`/`ANativeActivity_onCreate`, risoluzioni `.plt`, dispatch indiretto).
  - `Elf64Writer` (`EM_AARCH64`, `p_align=16KB`, `.rela.dyn` GOT, `DT_INIT_ARRAY`, `EmuxModuleDesc`).
- Implementato shim runtime (`libemux_shim.so`) iniettato negli APK ricompilati:
  - Arena 512 MB, heap 32-bit, stack per-thread, vtable `JNIEnv32`/`JavaVM32`, handle map JNI 32-bit, `RegisterNatives` stub DINAMICI, bridge `pthread` (mutex/cond/TLS 4 byte), `FILE*` tokens, 10 argomenti da stack, `printf` variadiche, `dlopen`/`dlsym` cross-module (remap `/system/lib` → `/system/lib64`) e traduttore JIT al volo per `libmono.so`.
- Pipeline APK & UI (Kotlin + Compose):
  - Griglia filtrata (mostra solo gli APK 32-bit, nasconde `output/` e `*_arm64.apk`).
  - **Pick APK** (`+` `OpenDocument`), salvataggio automatico con sovrascrittura in `Emux32/output/<nome>_arm64.apk`, **Save As** (`CreateDocument`), **Install** e **Share**.
  - `AxmlManifestPatcher`: `minSdkVersion < 21 → 21`, `targetSdkVersion < 30 → 30` (evita l'errore `android:exported` di Android 12+ sui vecchi manifest), `extractNativeLibs=true`.
  - Allineamento ZIP esatto (`CountingOutputStream`: 4096B per `.so`, 4B per `resources.arsc`) e firma v1/v2/v3 (`apksig` + `bcpkix`).

---

## 2. Stato dei test su dispositivo reale

Dispositivo testato: `realme RMX5085EEA` (`arm64`, Kernel `6.6.118-android15`).

### A. Card Wars (`com.turner.cardwars`)
- **Ricompilazione e installazione**: OK.
- **Avvio runtime verificato finora**:
  - `libmain.so` inizializzato (`[0x1100000..0x1109000)`).
  - `ANativeActivity_onCreate` (`kind=3`), `dlopen(/system/lib64/libandroid.so)`, 10 `dlsym(AMotionEvent_*)`, `JNI_OnLoad` (`kind=1`) e `RegisterNatives(load, unload) -> 0` **completati**.
- **Problemi aperti**:
  1. `E/Unity: Unable to find main` subito dopo `RegisterNatives` (la build `ccfcde9` aggiunge i log su `invoke_registered_native`, `JNI->FindClass` e `JNI->GetStringUTFChars` per vedere cosa succede dentro `NativeLoader.load` `0x1104ad8`).
  2. Thread secondario analytics (`com.comscore.utils.Connectivity`) lancia `NoClassDefFoundError: org.apache.http.params.BasicHttpParams` (dovuto a `targetSdkVersion=30` senza `org.apache.http.legacy`).

### B. Blood & Glory (`com.glu.gladiator`)
- **Ricompilazione e installazione**: OK (su Google Play Protect toccare *"Installa comunque"*).
- **Problema aperto**:
  - Crash immediato all'avvio in `libmzwinject.so` (`pc=0xa328`) con `SIGSEGV (SEGV_ACCERR)` su `x16 = x28 + 0x37000F00` (`x0=0x1b800980 + x2=0x1b800580`, fuori arena 512 MB) subito dopo `marshal_export_args(kind=2)`.

---

## 3. Comandi ADB pronti per nuovi test

1. **Log EmuxShim64**:
   ```cmd
   adb logcat -v time -s EmuxShim64
   ```
2. **Log Unity**:
   ```cmd
   adb logcat -v time -s Unity
   ```
3. **Log Crash & Runtime**:
   ```cmd
   adb logcat -v time -s AndroidRuntime:E libc:F DEBUG:F
   ```

---

## 4. Metodo di Lavoro & Prossimi Passi (Audit Offline → Fix in Batch)

Per evitare ricompilazioni e aggiornamenti continui su telefono ad ogni singolo log, si opera con flusso da recompiler desktop:
1. **Audit offline su PC**: analizzare direttamente i `.so` estratti di *Blood & Glory* (`libmzwinject.so` @ `0xa328`, `libngserv.so`, ecc.) e *Card Wars* (`libmain.so` @ `0x1104ad8`, `libunity.so`, `libmono.so`) sul PC per individuare **tutti insieme** gli opcode ARM32/Thumb-2 mancanti o decodificati male.
2. **Fix in batch unico**: applicare tutte le correzioni al decoder/emitter/shim in un solo blocco.
3. **Una sola build e verifica su dispositivo**: aggiornare Emux32 una sola volta e verificare con `adb logcat` (`EmuxShim64`, `Unity`, `AndroidRuntime:E libc:F DEBUG:F`).
