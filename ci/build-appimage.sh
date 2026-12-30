#!/bin/sh

set -eu

ARCH=$(uname -m)
export ARCH VERSION
export OUTPATH=./dist
export ADD_HOOKS="self-updater.hook:get-yt-dlp.hook"
#export UPINFO="gh-releases-zsync|${GITHUB_REPOSITORY%/*}|${GITHUB_REPOSITORY#*/}|latest|*$ARCH.AppImage.zsync"
export DESKTOP=/usr/share/applications/mpv.desktop
export ICON=/usr/share/icons/hicolor/128x128/apps/mpv.png
export APPNAME=mpv
export USE_HOST_DRIVERS=1
export URUNTIME_PRELOAD=1

TOOLS_COMMIT="c9a0fbdfb101c89e5625fb3bb312d245fe75fbcd"
SHARUN="https://raw.githubusercontent.com/pkgforge-dev/Anylinux-AppImages/$TOOLS_COMMIT/useful-tools/quick-sharun.sh"
DEBLOATED_PKGS="https://raw.githubusercontent.com/pkgforge-dev/Anylinux-AppImages/$TOOLS_COMMIT/useful-tools/get-debloated-pkgs.sh"
SHARUN_SHA256="42a8f55991c144a30b627ffe7036c177f45268c04b2d143923d2751b05bc2ecd"
DEBLOATED_PKGS_SHA256="5c7959999b4240db8c1870372f07888e9518d85b86992f6d2d4cb77d54af2103"

#Remove leftovers
rm -rf AppDir dist mpv-build

# ADD LIBRARIES
wget -4 --retry-connrefused --tries=30 "$SHARUN" -O ./quick-sharun
wget -4 --retry-connrefused --tries=30 "$DEBLOATED_PKGS" -O ./get-debloated-pkgs
echo "$SHARUN_SHA256  ./quick-sharun" | sha256sum -c -
echo "$DEBLOATED_PKGS_SHA256  ./get-debloated-pkgs" | sha256sum -c -
chmod +x ./quick-sharun ./get-debloated-pkgs

echo "Installing debloated packages..."
echo "---------------------------------------------------------------"
./get-debloated-pkgs --add-common --prefer-nano

echo "Building mpv..."
echo "---------------------------------------------------------------"
git clone "https://github.com/mpv-player/mpv-build.git" ./mpv-build
cd ./mpv-build

if [ "${DEVEL_RELEASE-}" = 1 ]; then
    ./use-mpv-master
else
    ./use-mpv-release
fi

echo "--enable-libdav1d"       >> ./ffmpeg_options
echo "--enable-small"          >> ./ffmpeg_options
echo "--disable-gnutls"        >> ./ffmpeg_options
echo "--enable-openssl"        >> ./ffmpeg_options
echo "--enable-version3"       >> ./ffmpeg_options
echo "--disable-librsvg"       >> ./ffmpeg_options
echo "--disable-programs"      >> ./ffmpeg_options
echo "--disable-encoders"      >> ./ffmpeg_options
echo "--enable-encoder=rawvideo" >> ./ffmpeg_options
echo "--enable-encoder=png"    >> ./ffmpeg_options
echo "--disable-muxers"        >> ./ffmpeg_options
echo "--enable-muxer=mp4"      >> ./ffmpeg_options
echo "--enable-muxer=matroska" >> ./ffmpeg_options
echo "--enable-muxer=webm"     >> ./ffmpeg_options
echo "--enable-muxer=image2"   >> ./ffmpeg_options
echo "--disable-avdevice"      >> ./ffmpeg_options
echo "--enable-vdpau"          >> ./ffmpeg_options
echo "-Dlibmpv=false"          >> ./mpv_options
echo "-Dlibbluray=disabled"    >> ./mpv_options
echo "-Dvapoursynth=disabled"  >> ./mpv_options
echo "-Dpipewire=disabled"     >> ./mpv_options
echo "-Drubberband=disabled"   >> ./mpv_options
echo "-Dlibavdevice=disabled"  >> ./mpv_options
echo "-Dgl-x11=enabled"        >> ./mpv_options
echo "-Dvdpau=enabled"         >> ./mpv_options

# install in /usr rather than /usr/local
sed -i -e 's|meson setup build|meson setup build --prefix=/usr|' ./scripts/mpv-config

# Same as ./rebuild, with the ffmpeg sources patched in between.
# --enable-small makes ffmpeg drop the codec names (codec_desc.c) and the
# profile names (profiles.c), so mpv prints no codec and no "HW:" line in its
# stats overlay, which looks like hardware decoding is off.
# codec_desc.c refers to the tables of profiles.c, so both need the patch.
export LC_ALL=C
./update
sed -i 's/NULL_IF_CONFIG_SMALL(\(.*\)),$/\1,/' ./ffmpeg/libavcodec/codec_desc.c
sed -i 's/^#if !CONFIG_SMALL$/#if 1/' ./ffmpeg/libavcodec/profiles.c
./clean
./build -j$(nproc)
sudo ./install
/usr/bin/mpv --version | awk '{print $2; exit}' > ~/version
cd ..

echo "All done!"
echo "---------------------------------------------------------------"

# Deploy dependencies
./quick-sharun /usr/bin/mpv

# mpv only supports LC_NUMERIC=C or LC_NUMERIC=C.UTF-8
# https://github.com/mpv-player/mpv/blob/c41ee4b95fa8d9827be943247249eae56b372847/player/main.c#L248-L264
# so we cannot be relying on anylinux.so to set the locale to anything else
echo 'LC_ALL=C.UTF-8' >> ./AppDir/.env

# Additional changes can be done in between here

# Turn AppDir into AppImage
./quick-sharun --make-appimage

# Test the app for 12 seconds, if the test fails due to the app
# having issues running in the CI use --simple-test instead
./quick-sharun --test ./dist/*.AppImage ./test-video.mp4
