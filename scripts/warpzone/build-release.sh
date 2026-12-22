#!/bin/bash
# Build one release package of Transport Tycoon Deluxe (OpenTTD with Warpzone) into dist/.
#   scripts/warpzone/build-release.sh linux|windows|macos|android|portmaster
#
#   linux       dist/transport-tycoon-deluxe-<V>-linux-x86_64.tar.gz   (Debian 12 or newer; bundles its libraries)
#   windows     dist/transport-tycoon-deluxe-<V>-windows-x86_64.zip    (cross-built with mingw-w64, posix threads)
#   macos       dist/transport-tycoon-deluxe-<V>-macos-universal.tar.gz (on macOS: vcpkg, arm64 + x86_64, ad-hoc signed)
#   android     dist/transport-tycoon-deluxe-<V>-android.apk           (arm64-v8a, SDL2 activity)
#   portmaster  dist/transport-tycoon-deluxe-<V>-portmaster.zip        (aarch64 Linux handhelds, cross-built with zig)
#
# Downloads (libwarpzone at the version in packaging/warpzone/libwarpzone-version,
# the OpenGFX/OpenSFX/OpenMSX base sets, dependency sources) are checked against
# their SHA-256 and kept in .deps/ (DEPS_DIR). Optional environment:
#   WARPZONE_KIT_ROOT   a directory with unpacked libwarpzone packages per target (<root>/<triple>/lib, include)
#   EXTRA_CMAKE_ARGS    more arguments for the game's cmake (e.g. a sysroot's paths)
#   ANDROID_HOME, JAVA_HOME, ANDROID_KEYSTORE (+ ANDROID_KEYSTORE_PASSWORD)   android
#   VCPKG_ROOT          macos (OpenTTD's own vcpkg manifest)
#   ZIG                 portmaster (zig 0.13)
set -euo pipefail
P=$(cd "$(dirname "$0")/../.." && pwd); cd "$P"
TARGET=${1:?usage: build-release.sh linux|windows|macos|android|portmaster}
V=$(tr -d ' \n' < VERSION)
NAME=transport-tycoon-deluxe
D=${DEPS_DIR:-$P/.deps}
J=$(nproc 2>/dev/null || sysctl -n hw.logicalcpu)
W=$(tr -d ' \n' < packaging/warpzone/libwarpzone-version)
WARPZONE_RELEASES=https://github.com/warpzone-gg/warpzone/releases/download
SDL2_VERSION=2.30.9
read -r -a EXTRA <<< "${EXTRA_CMAKE_ARGS:-}"
mkdir -p "$D/dl" dist

sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }

# fetch <url> <sha256>: download once into .deps/dl, verified; prints the path.
fetch() {
	local f=$D/dl/${1##*/}
	if [ ! -f "$f" ] || [ "$(sha256 "$f")" != "$2" ]; then
		curl -fsSL --retry 3 -o "$f.part" "$1"
		[ "$(sha256 "$f.part")" = "$2" ] || { echo "checksum mismatch: $1" >&2; exit 1; }
		mv "$f.part" "$f"
	fi
	echo "$f"
}

# kit <triple>: the unpacked libwarpzone package for a target; prints its directory.
kit() {
	if [ -n "${WARPZONE_KIT_ROOT:-}" ]; then echo "$WARPZONE_KIT_ROOT/$1"; return; fi
	local dir=$D/libwarpzone-$W-$1 ext=tar.gz
	case $1 in *windows*) ext=zip;; esac
	if [ ! -f "$dir/include/warpzone.h" ]; then
		local sums=$D/dl/libwarpzone-$W-SHA256SUMS a=libwarpzone-$W-$1.$ext
		[ -f "$sums" ] || curl -fsSL --retry 3 -o "$sums" "$WARPZONE_RELEASES/v$W/SHA256SUMS"
		local f; f=$(fetch "$WARPZONE_RELEASES/v$W/$a" "$(grep " $a\$" "$sums" | cut -d' ' -f1)")
		rm -rf "$dir"
		if [ $ext = zip ]; then (cd "$D" && unzip -q "$f"); else tar -C "$D" -xzf "$f"; fi
	fi
	echo "$dir"
}

# basesets: OpenGFX, OpenSFX, OpenMSX (free replacements for the original game's data) as .tar in .deps/basesets.
basesets() {
	local b=$D/basesets; mkdir -p "$b"
	if [ ! -f "$b/openmsx-0.4.2.tar" ]; then
		for z in "$(fetch https://cdn.openttd.org/opengfx-releases/7.1/opengfx-7.1-all.zip 928fcf34efd0719a3560cbab6821d71ce686b6315e8825360fba87a7a94d7846)" \
			"$(fetch https://cdn.openttd.org/opensfx-releases/1.0.3/opensfx-1.0.3-all.zip e0a218b7dd9438e701503b0f84c25a97c1c11b7c2f025323fb19d6db16ef3759)" \
			"$(fetch https://cdn.openttd.org/openmsx-releases/0.4.2/openmsx-0.4.2-all.zip 5a4277a2e62d87f2952ea5020dc20fb2f6ffafdccf9913fbf35ad45ee30ec762)"; do
			unzip -qo "$z" -d "$b"
		done
	fi
	echo "$b"
}

sdl2_source() {
	if [ ! -d "$D/SDL2-$SDL2_VERSION" ]; then
		tar -C "$D" -xzf "$(fetch https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VERSION/SDL2-$SDL2_VERSION.tar.gz 24b574f71c87a763f50704bbb630cbe38298d544a1f890f099a4696b1d6beba4)"
	fi
	echo "$D/SDL2-$SDL2_VERSION"
}

# host_tools: strgen and settingsgen for the machine that builds (cross builds need them).
host_tools() {
	if [ ! -f build/host/strgen.cmake ] && [ ! -f build/linux/strgen.cmake ]; then
		cmake -S . -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPTION_TOOLS_ONLY=ON >/dev/null
		cmake --build build/host -j"$J" --target tools >&2
	fi
	if [ -f build/host/strgen.cmake ]; then echo "$P/build/host"; else echo "$P/build/linux"; fi
}

# stage_data <dir>: what every package adds to OpenTTD's own files.
stage_data() {
	local b; b=$(basesets)
	mkdir -p "$1/baseset" "$1/ai/library"
	cp "$b"/opengfx-7.1.tar "$b"/opensfx-1.0.3.tar "$b"/openmsx-0.4.2.tar "$1/baseset/"
	# Bundled AIs (GPL v2, from OpenTTD's content service) and the rated bot pool.
	cp packaging/warpzone/ai-bundle/*.tar "$1/ai/"
	cp packaging/warpzone/ai-bundle/library/*.tar "$1/ai/library/"
	cp packaging/warpzone/warpzone-bots.json "$1/ai/"
	cp scripts/warpzone/README-warpzone.txt "$1/README-warpzone.txt"
}

stage_licences() { # <dir> <kit dir>
	mkdir -p "$1/licenses/libwarpzone"
	cp "$2"/LICENSE-MIT "$2"/LICENSE-APACHE "$2"/THIRD-PARTY-NOTICES.html "$1/licenses/libwarpzone/"
}

ZIP_CMD=${ZIP_CMD:-zip}

case $TARGET in
linux)
	K=$(kit x86_64-linux-gnu)
	cmake -S . -B build/linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPTION_INSTALL_FHS=OFF \
		-DOPTION_PACKAGE_DEPENDENCIES=ON -DCMAKE_EXE_LINKER_FLAGS=-Wl,--disable-new-dtags \
		-DWARPZONE_KIT_DIR="$K" "${EXTRA[@]}" >/dev/null
	cmake --build build/linux -j"$J" --target openttd
	ST=$P/build/stage-linux; rm -rf "$ST"
	(cd build/linux && cmake --install . --prefix "$ST/$NAME" >/dev/null)
	rm -rf "$ST/$NAME/usr"
	stage_data "$ST/$NAME"; stage_licences "$ST/$NAME" "$K"
	cp scripts/warpzone/launch-linux.sh "$ST/$NAME/$NAME.sh"; chmod +x "$ST/$NAME/$NAME.sh"
	OUT=dist/$NAME-$V-linux-x86_64.tar.gz
	tar -C "$ST" -czf "$OUT" "$NAME"
	;;

windows)
	K=$(kit x86_64-windows-gnu)
	H=$(host_tools)
	PFX=$D/win-prefix TC=$P/scripts/warpzone/mingw-toolchain.cmake
	if [ ! -f "$PFX/lib/liblzo2.a" ]; then
		WB=$D/win-build; rm -rf "$WB"; mkdir -p "$WB" "$PFX"
		tar -C "$WB" -xzf "$(fetch https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23)"
		tar -C "$WB" -xzf "$(fetch https://github.com/tukaani-project/xz/releases/download/v5.6.3/xz-5.6.3.tar.gz b1d45295d3f71f25a4c9101bd7c8d16cb56348bbef3bbc738da0351e17c73317)"
		tar -C "$WB" -xJf "$(fetch https://download.sourceforge.net/libpng/libpng-1.6.44.tar.xz 60c4da1d5b7f0aa8d158da48e8f8afa9773c1c8baa5d21974df61f1886b8ce8e)"
		tar -C "$WB" -xzf "$(fetch https://www.oberhumer.com/opensource/lzo/download/lzo-2.10.tar.gz c0f892943208266f9b6543b3ae308fab6284c5c90e627931446fb49b4221a072)"
		cm() { cmake -S "$WB/$1" -B "$WB/$1-build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TC" -DWZ_WIN_PREFIX="$PFX" \
			-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PFX" -DBUILD_SHARED_LIBS=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "${@:2}" >/dev/null
			cmake --build "$WB/$1-build" -j"$J" >/dev/null; cmake --install "$WB/$1-build" >/dev/null; }
		cm zlib-1.3.1 -DZLIB_BUILD_EXAMPLES=OFF
		rm -f "$PFX"/lib/libzlib.dll.a "$PFX"/bin/libzlib.dll; cp "$PFX/lib/libzlibstatic.a" "$PFX/lib/libz.a"
		cm xz-5.6.3 -DXZ_NLS=OFF -DXZ_TOOL_XZ=OFF -DXZ_TOOL_XZDEC=OFF -DXZ_TOOL_LZMADEC=OFF -DXZ_TOOL_LZMAINFO=OFF \
			-DXZ_TOOL_SCRIPTS=OFF -DXZ_DOC=OFF -DBUILD_TESTING=OFF
		cm libpng-1.6.44 -DPNG_SHARED=OFF -DPNG_TESTS=OFF -DPNG_TOOLS=OFF -DZLIB_ROOT="$PFX" -DZLIB_LIBRARY="$PFX/lib/libz.a" -DZLIB_INCLUDE_DIR="$PFX/include"
		cm lzo-2.10 -DENABLE_STATIC=ON -DENABLE_SHARED=OFF
	fi
	cmake -S . -B build/windows -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TC" -DWZ_WIN_PREFIX="$PFX" \
		-DCMAKE_BUILD_TYPE=Release -DOPTION_INSTALL_FHS=OFF -DCMAKE_PREFIX_PATH="$PFX" -DZLIB_ROOT="$PFX" \
		-DZLIB_LIBRARY="$PFX/lib/libz.a" -DHOST_BINARY_DIR="$H" -DWARPZONE_KIT_DIR="$K" >/dev/null
	cmake --build build/windows -j"$J" --target openttd
	ST=$P/build/stage-windows; rm -rf "$ST"
	(cd build/windows && cmake --install . --prefix "$ST/$NAME" >/dev/null)
	x86_64-w64-mingw32-strip "$ST/$NAME/openttd.exe"
	mv "$ST/$NAME/openttd.exe" "$ST/$NAME/$NAME.exe"
	stage_data "$ST/$NAME"; stage_licences "$ST/$NAME" "$K"
	OUT=dist/$NAME-$V-windows-x86_64.zip
	rm -f "$OUT"; (cd "$ST" && "$ZIP_CMD" -qr9 "$P/$OUT" "$NAME")
	;;

macos)
	: "${VCPKG_ROOT:?macos needs VCPKG_ROOT (vcpkg for the manifest in vcpkg.json)}"
	K=$(kit universal-apple-darwin)
	export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-11.0}
	H=$(host_tools)
	for a in arm64:arm64-osx x86_64:x64-osx; do
		cmake -S . -B "build/macos-${a%%:*}" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="${a%%:*}" \
			-DVCPKG_TARGET_TRIPLET="${a##*:}" -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
			-DHOST_BINARY_DIR="$H" -DWARPZONE_KIT_DIR="$K" -DCMAKE_DISABLE_FIND_PACKAGE_unofficial-breakpad=ON >/dev/null
		cmake --build "build/macos-${a%%:*}" -j"$J" --target openttd
	done
	# One universal binary, then CPack's bundle (OpenTTD.app) from the x86_64 build directory.
	lipo -create -output build/openttd-universal build/macos-arm64/openttd build/macos-x86_64/openttd
	mv build/openttd-universal build/macos-x86_64/openttd
	(cd build/macos-x86_64 && rm -rf _CPack_Packages bundles && cpack >/dev/null)
	APP_SRC=$(ls -d build/macos-x86_64/_CPack_Packages/*/Bundle/openttd-*/OpenTTD.app | head -1)
	ST=$P/build/stage-macos; rm -rf "$ST"; mkdir -p "$ST"
	APP="$ST/Transport Tycoon Deluxe.app"
	cp -R "$APP_SRC" "$APP"
	stage_data "$APP/Contents/Resources"; stage_licences "$APP/Contents/Resources" "$K"
	plutil -replace CFBundleName -string "Transport Tycoon Deluxe" "$APP/Contents/Info.plist" 2>/dev/null || true
	plutil -replace CFBundleIdentifier -string "gg.warpzone.transporttycoon" "$APP/Contents/Info.plist" 2>/dev/null || true
	# Ad-hoc signature: no Apple developer account, so not notarized (see README: first start).
	codesign --force --deep --sign - "$APP"
	OUT=dist/$NAME-$V-macos-universal.tar.gz
	tar -C "$ST" -czf "$OUT" "Transport Tycoon Deluxe.app"
	;;

android)
	: "${ANDROID_HOME:?android needs ANDROID_HOME (NDK 27.2.12479018, build-tools 34.0.0, platform 34)}"
	K=$(kit aarch64-linux-android)
	H=$(host_tools)
	SDL=$(sdl2_source)
	NDK=${ANDROID_NDK:-$ANDROID_HOME/ndk/27.2.12479018}
	BT=$ANDROID_HOME/build-tools/34.0.0
	JAR=$ANDROID_HOME/platforms/android-34/android.jar
	JBIN=${JAVA_HOME:+$JAVA_HOME/bin/}
	[ -z "${JAVA_HOME:-}" ] || export PATH=$JAVA_HOME/bin:$PATH  # d8 and apksigner run java
	TC=(-DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=24 -DCMAKE_BUILD_TYPE=Release)
	B=$P/build/android
	if [ ! -f "$B/sdl2/prefix/lib/libSDL2.so" ]; then
		cmake -S "$SDL" -B "$B/sdl2/build" -G Ninja "${TC[@]}" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF \
			-DCMAKE_INSTALL_PREFIX="$B/sdl2/prefix" >/dev/null
		cmake --build "$B/sdl2/build" -j"$J"
		cmake --install "$B/sdl2/build" >/dev/null
	fi
	NOPKG=(); for p in ICU Harfbuzz Freetype Fontconfig Fluidsynth CURL LZO PNG LibLZMA Allegro OpusFile Grfcodec Pandoc Doxygen unofficial-breakpad OpenGL; do NOPKG+=(-DCMAKE_DISABLE_FIND_PACKAGE_$p=ON); done
	PKG_CONFIG_LIBDIR=/nonexistent cmake -S . -B "$B/game" -G Ninja "${TC[@]}" "${NOPKG[@]}" -DOPTION_INSTALL_FHS=OFF -DOPTION_TOOLS_ONLY=OFF \
		-DHOST_BINARY_DIR="$H" -DSDL2_DIR="$B/sdl2/prefix/lib/cmake/SDL2" -DCMAKE_FIND_ROOT_PATH="$B/sdl2/prefix" \
		-DWARPZONE_KIT_DIR="$K" >/dev/null
	cmake --build "$B/game" -j"$J" --target main language_files ai_compat_files gs_compat_files
	# Game files (lang, baseset, ai, game), unpacked by the activity on its first start. No music on
	# Android (no MIDI synth), so no OpenMSX.
	ST=$B/stage; rm -rf "$ST"; mkdir -p "$ST/assets/game" "$ST/lib/arm64-v8a" "$ST/classes" "$ST/data"
	cmake --install "$B/game" --component language_files --prefix "$ST/data" >/dev/null
	stage_data "$ST/data"
	cp -r "$ST/data/lang" "$ST/data/baseset" "$ST/data/ai" "$ST/data/game" "$ST/assets/game/"
	rm -f "$ST/assets/game/baseset/"openmsx-*.tar "$ST/assets/game/baseset/"*.ttf
	cp scripts/warpzone/README-warpzone.txt COPYING.md "$ST/assets/game/"
	stage_licences "$ST/assets/game" "$K"
	cp "$B/game/libmain.so" "$B/sdl2/prefix/lib/libSDL2.so" "$ST/lib/arm64-v8a/"
	"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$ST/lib/arm64-v8a/"*.so
	cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$ST/lib/arm64-v8a/" 2>/dev/null || true
	# Java: SDL's activity + ours, BuildInfo with the version and the Warpzone server for crash reports.
	mkdir -p "$ST/gen/gg/warpzone/transporttycoon"
	cat > "$ST/gen/gg/warpzone/transporttycoon/BuildInfo.java" <<-EOF
	package gg.warpzone.transporttycoon;
	final class BuildInfo {
	    static final String VERSION = "$V";
	    static final String SERVER = "https://warpzone.gg";
	}
	EOF
	"${JBIN}javac" -encoding UTF-8 -nowarn -source 8 -target 8 -cp "$JAR" -d "$ST/classes" \
		$(find "$SDL/android-project/app/src/main/java" packaging/android/src "$ST/gen" -name '*.java') 2>&1 | grep -v "^warning\|^Note\|bootstrap" || true
	"$BT/d8" --release --min-api 24 --lib "$JAR" --output "$ST" $(find "$ST/classes" -name '*.class')
	CODE=$(echo "$V" | { IFS=. read -r a b c; echo $((a * 1000000 + b * 1000 + ${c%%[!0-9]*})); })
	sed -e "s/@VERSION@/$V/" -e "s/@VERSION_CODE@/$CODE/" packaging/android/AndroidManifest.xml > "$ST/AndroidManifest.xml"
	mkdir -p "$ST/res/drawable" "$ST/res/values"
	cp media/openttd.256.png "$ST/res/drawable/icon.png"
	cp packaging/android/res/values/strings.xml "$ST/res/values/"
	"$BT/aapt2" compile --dir "$ST/res" -o "$ST/res.zip"
	"$BT/aapt2" link -o "$ST/base.apk" -I "$JAR" --manifest "$ST/AndroidManifest.xml" -A "$ST/assets" "$ST/res.zip" \
		--min-sdk-version 24 --target-sdk-version 34 --version-code "$CODE" --version-name "$V"
	(cd "$ST" && "$ZIP_CMD" -q base.apk classes.dex && "$ZIP_CMD" -q -r base.apk lib)
	"$BT/zipalign" -f -p 4 "$ST/base.apk" "$ST/aligned.apk"
	# Signing: the release key from ANDROID_KEYSTORE (CI secret); without one a throwaway key, for tests.
	KS=${ANDROID_KEYSTORE:-$B/test.keystore} KP=${ANDROID_KEYSTORE_PASSWORD:-android}
	if [ ! -f "$KS" ]; then
		"${JBIN}keytool" -genkeypair -keystore "$KS" -storepass "$KP" -alias test -keyalg RSA -keysize 2048 \
			-validity 3650 -dname "CN=Test build" >/dev/null 2>&1
	fi
	OUT=dist/$NAME-$V-android.apk
	printf '%s' "$KP" > "$B/ks.pass"
	"$BT/apksigner" sign --ks "$KS" --ks-pass "file:$B/ks.pass" --out "$OUT" "$ST/aligned.apk"
	rm -f "$B/ks.pass" "$OUT.idsig"
	;;

portmaster)
	: "${ZIG:=$P/tools/zig/zig}"; export ZIG
	K=$(kit aarch64-linux-gnu)
	H=$(host_tools)
	SDL=$(sdl2_source)
	TCF=$P/scripts/warpzone/zig-aarch64-toolchain.cmake
	B=$P/build/portmaster PREFIX=$P/build/portmaster/prefix PORT=transporttycoon
	export XDG_CACHE_HOME=${XDG_CACHE_HOME:-$D/cache} ZIG_GLOBAL_CACHE_DIR=${ZIG_GLOBAL_CACHE_DIR:-$D/cache/zig}
	mkdir -p "$PREFIX"
	dep() { # name tarball cmake-args...
		local n=$1 tgz=$2; shift 2
		[ -f "$B/$n.done" ] && return
		rm -rf "$B/src-$n"; mkdir -p "$B/src-$n"; tar -C "$B/src-$n" --strip-components=1 -xzf "$tgz"
		cmake -S "$B/src-$n" -B "$B/build-$n" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TCF" -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@" >/dev/null
		cmake --build "$B/build-$n" -j"$J" >/dev/null
		cmake --install "$B/build-$n" >/dev/null
		touch "$B/$n.done"
	}
	dep zlib "$(fetch https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23)" -DZLIB_BUILD_EXAMPLES=OFF
	rm -f "$PREFIX"/lib/libz.so*  # static only
	dep xz "$(fetch https://github.com/tukaani-project/xz/releases/download/v5.6.3/xz-5.6.3.tar.gz b1d45295d3f71f25a4c9101bd7c8d16cb56348bbef3bbc738da0351e17c73317)" \
		-DBUILD_SHARED_LIBS=OFF -DXZ_TOOL_XZ=OFF -DXZ_TOOL_XZDEC=OFF -DXZ_TOOL_LZMADEC=OFF -DXZ_TOOL_LZMAINFO=OFF -DXZ_TOOL_SCRIPTS=OFF \
		-DXZ_DOXYGEN=OFF -DXZ_NLS=OFF -DXZ_DOC=OFF -DXZ_TOOL_SYMLINKS=OFF -DXZ_TOOL_SYMLINKS_LZMA=OFF
	if [ ! -f "$B/sdl2.done" ]; then
		# Headers and libSDL2-2.0.so.0 to link against; the handheld brings its own build.
		cmake -S "$SDL" -B "$B/build-sdl2" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TCF" -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_INSTALL_PREFIX="$PREFIX" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_X11=OFF -DSDL_WAYLAND=OFF \
			-DSDL_KMSDRM=OFF -DSDL_OPENGL=OFF -DSDL_OPENGLES=OFF -DSDL_VULKAN=OFF -DSDL_PULSEAUDIO=OFF -DSDL_PIPEWIRE=OFF \
			-DSDL_ALSA=OFF -DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_LIBSAMPLERATE=OFF -DSDL_IBUS=OFF -DSDL_DBUS=OFF -DSDL_LIBUDEV=OFF \
			-DSDL_HIDAPI=OFF -DSDL_RPATH=OFF >/dev/null
		cmake --build "$B/build-sdl2" -j"$J" >/dev/null
		cmake --install "$B/build-sdl2" >/dev/null
		touch "$B/sdl2.done"
	fi
	NOPKG=(); for p in ICU Harfbuzz Freetype Fontconfig Fluidsynth CURL LZO PNG Allegro OpusFile Grfcodec Pandoc Doxygen unofficial-breakpad OpenGL; do NOPKG+=(-DCMAKE_DISABLE_FIND_PACKAGE_$p=ON); done
	PKG_CONFIG_LIBDIR=/nonexistent cmake -S . -B "$B/game" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TCF" -DCMAKE_BUILD_TYPE=Release "${NOPKG[@]}" \
		-DCMAKE_FIND_ROOT_PATH="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX" -DSDL2_DIR="$PREFIX/lib/cmake/SDL2" \
		-DZLIB_ROOT="$PREFIX" -DZLIB_LIBRARY="$PREFIX/lib/libz.a" -DZLIB_INCLUDE_DIR="$PREFIX/include" \
		-DLIBLZMA_INCLUDE_DIR="$PREFIX/include" -DLIBLZMA_LIBRARY="$PREFIX/lib/liblzma.a" -DCMAKE_DISABLE_FIND_PACKAGE_LibLZMA=OFF \
		-DOPTION_INSTALL_FHS=OFF -DHOST_BINARY_DIR="$H" -DCMAKE_SKIP_RPATH=ON -DCMAKE_EXE_LINKER_FLAGS= \
		-DWARPZONE_KIT_DIR="$K" >/dev/null
	cmake --build "$B/game" -j"$J" --target openttd language_files
	ST=$B/stage; rm -rf "$ST"; mkdir -p "$ST/$PORT/libs"
	cmake --install "$B/game" --component language_files --prefix "$ST/$PORT" >/dev/null
	stage_data "$ST/$PORT"; stage_licences "$ST/$PORT" "$K"
	rm -rf "$ST/$PORT/scripts"
	rm -f "$ST/$PORT/baseset/"*.ttf
	cp COPYING.md "$ST/$PORT/"
	cp "$B/game/openttd" "$ST/$PORT/$NAME"
	"$ZIG" objcopy --strip-all "$ST/$PORT/$NAME" "$ST/$PORT/$NAME.stripped" 2>/dev/null && mv "$ST/$PORT/$NAME.stripped" "$ST/$PORT/$NAME" || true
	chmod +x "$ST/$PORT/$NAME"
	sed "s/@VERSION@/$V/" scripts/warpzone/portmaster/port.json > "$ST/$PORT/port.json"
	cp "scripts/warpzone/portmaster/Transport Tycoon Deluxe.sh" "$ST/"
	chmod +x "$ST/Transport Tycoon Deluxe.sh"
	OUT=dist/$NAME-$V-portmaster.zip
	rm -f "$OUT"; (cd "$ST" && "$ZIP_CMD" -qr9 "$P/$OUT" "Transport Tycoon Deluxe.sh" "$PORT")
	;;

*)
	echo "unknown target $TARGET" >&2; exit 2;;
esac
echo "$OUT"
