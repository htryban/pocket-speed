#!/bin/sh
# Builds the LSPosed module APK. No Gradle or NDK: JDK 17+, clang + lld, aapt2, d8, zipalign, apksigner.
set -eu
cd "$(dirname "$0")"
ANDROID_JAR=${ANDROID_JAR:-/opt/android-sdk/android-36/android.jar}
AAPT_JAR=${AAPT_JAR:-/opt/android-sdk/android-11/android.jar}
D8_JAR=${D8_JAR:-/opt/android-sdk/android-16/lib/d8.jar}
KEYSTORE=${KEYSTORE:-$HOME/.android/freeformunlock.jks}
JNI_INCLUDE=${JNI_INCLUDE:-$(dirname "$(find /usr/lib/jvm -name jni.h | head -1)")}
OUT=build
rm -rf "$OUT"; mkdir -p "$OUT/stubs" "$OUT/classes" "$OUT/dex" "$OUT/native/stub" "$OUT/apk/lib/arm64-v8a"

# Native library. Bionic's arm64 ABI matches what we use, so a stock clang targeting
# aarch64-linux-gnu works when linked against stub libc/liblog (only for the DT_NEEDED entries).
CFLAGS="--target=aarch64-linux-gnu -fPIC -O2 -Wall -Wextra -fno-stack-protector -fvisibility=hidden -mno-outline-atomics -funwind-tables"
LDFLAGS="-shared -nostdlib -fuse-ld=lld -Wl,-z,max-page-size=16384 -Wl,-z,now -Wl,-z,relro -Wl,--hash-style=both"
echo 'void mprotect(void) {} void getauxval(void) {} void vsnprintf(void) {} void open(void) {} void write(void) {} void close(void) {} void memcpy(void) {} void strcmp(void) {} void memset(void) {} void gettid(void) {} void prctl(void) {}' > "$OUT/native/stub/libc.c"
echo 'void dl_iterate_phdr(void) {} void dlsym(void) {}' > "$OUT/native/stub/libdl.c"
echo 'void __android_log_print(void) {}' > "$OUT/native/stub/liblog.c"
for l in libc libdl liblog; do
    clang --target=aarch64-linux-gnu -fPIC -w $LDFLAGS -Wl,-soname,$l.so -o "$OUT/native/stub/$l.so" "$OUT/native/stub/$l.c"
done
clang $CFLAGS -I"$JNI_INCLUDE" -I"$JNI_INCLUDE/linux" $LDFLAGS -Wl,-soname,libpocketspeed.so -Wl,--no-undefined \
    -o "$OUT/apk/lib/arm64-v8a/libpocketspeed.so" app/jni/pocketspeed.c app/jni/il2cpp_api.c app/jni/dump.c app/jni/reveal.c app/jni/theme.c \
    "$OUT/native/stub/libc.so" "$OUT/native/stub/libdl.so" "$OUT/native/stub/liblog.so"
llvm-strip --strip-unneeded "$OUT/apk/lib/arm64-v8a/libpocketspeed.so"

javac -nowarn --release 17 -cp "$ANDROID_JAR" -d "$OUT/stubs" $(find app/stubs app/libxposed-api -name '*.java')
javac -Xlint:-options --release 17 -cp "$ANDROID_JAR:$OUT/stubs" -d "$OUT/classes" $(find app/src -name '*.java')
java -cp "$D8_JAR" com.android.tools.r8.D8 --release --min-api 34 --lib "$ANDROID_JAR" --classpath "$OUT/stubs" \
    --output "$OUT/dex" $(find "$OUT/classes" -name '*.class')
aapt2 compile --dir app/res -o "$OUT/app-res.zip"
aapt2 link -I "$AAPT_JAR" --manifest app/AndroidManifest.xml -o "$OUT/app.apk" "$OUT/app-res.zip"
(cd "$OUT/dex" && zip -q ../app.apk classes.dex)
(cd "$OUT/apk" && zip -q -0 ../app.apk lib/arm64-v8a/libpocketspeed.so)  # stored: loadable from the APK
(cd app/meta && zip -qr ../../"$OUT"/app.apk META-INF)
zipalign -f -p 4 "$OUT/app.apk" "$OUT/aligned.apk"
apksigner sign --ks "$KEYSTORE" --ks-pass pass:android --ks-key-alias key --v4-signing-enabled false \
    --out "$OUT/PocketSpeed.apk" "$OUT/aligned.apk"
echo "Built $OUT/PocketSpeed.apk"
