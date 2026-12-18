# Regole Progetto Porting Android 32-bit -> 64-bit (arm64-v8a)

## 1. Analisi Preliminare Obbligatoria
- Prima di modificare qualsiasi file, scansiona ricorsivamente l'intero progetto (inclusi `lib/`, `assets/`, `res/` e sottocartelle) per elencare tutti i file `.so` e tutte le chiamate `System.load` / `System.loadLibrary` nello Smali/Java.
- Estrai sempre i simboli esportati (`nm -D` o `readelf -Ws`) dalla libreria originale a 32-bit prima di generare codice C++ a 64-bit.

## 2. Gestione Librerie (Classificazione)
- **SDK morti / Analytics / Ads** (es. Flurry, Tapjoy, tracker legacy): crea uno stub C++ pulito a 64-bit che esporta le stesse identiche firme `JNI_OnLoad` e `Java_*` restituendo valori neutri senza bloccare il thread.
- **Motore di gioco** (es. Unity/Mono): non riscrivere da zero; verifica compatibilità ABI e bridge JNI.
- **Librerie proprietarie e sottocartelle**: sposta ogni libreria dinamica dentro `lib/arm64-v8a/` e aggiorna eventuali caricamenti da percorsi custom per evitare blocchi SELinux/W^X.

## 3. Regole di Compilazione C/C++ & JNI
- Usa sempre tipi a 64-bit sicuri (`int64_t`, `jlong` per puntatori nativi passati a Java; mai `jint` o `long`).
- Compila con Android NDK targettizzando `arm64-v8a` e flag linker `-Wl,-z,max-page-size=16384` (compatibilità 16KB page size per dispositivi recenti).
- Aggiungi log di debug (`__android_log_print`) all'ingresso e all'uscita di ogni `JNI_OnLoad` e delle funzioni grafiche/inizializzazione per individuare esattamente dove si ferma il flusso.

## 4. Debug Logcat
- Analizza sempre il log completo dal lancio dell'Activity fino al freeze filtrando per `linker`, `dlopen`, `JNI`, `AndroidRuntime`, `EGL`, `OpenGL` e i tag custom delle librerie.
