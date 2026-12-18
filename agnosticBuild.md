# Remmina ARD Plugin: Local Build Changes

This README documents the local changes to `aczo/remmina-ard` made while building the native Apple Remote Desktop plugin on `smegol`.

> **Status:** The user reported that the native ARD plugin works after rebuilding it against locally installed FFmpeg libraries and testing Remmina with the X11 GTK backend. This record does not establish that every ARD feature, including bidirectional clipboard synchronization, has been verified.

## Background

Project checkout used during troubleshooting:

```text
/home/michael/src/remmina-ard-main
```

The original prebuilt plugin and initial local build expected the following FFmpeg runtime libraries:

```text
libswscale.so.7
libavutil.so.58
libavcodec.so.60
```

Those libraries were not available on the host. `ldd` reported all three as `not found`, and the linker failed with errors such as `cannot find -l:libswscale.so.7`.

The host's `pkg-config --modversion` output was:

| Component | Version reported locally |
| --- | --- |
| libswscale | 9.5.102 |
| libavutil | 60.26.102 |
| libavcodec | 62.28.102 |

The specific OS release and the installed Remmina version were **not recorded** in the troubleshooting transcript. Do not assume this configuration applies unchanged to another system.

## Source changes

The hardcoded FFmpeg shared-library filenames were found in two CMake files:

- `src/CMakeLists.txt`
- `remmina/plugins/ard/CMakeLists.txt`

The original values were:

```cmake
set(ARD_FFMPEG_SWSCALE_LIB "-l:libswscale.so.7")
set(ARD_FFMPEG_AVUTIL_LIB "-l:libavutil.so.58")
set(ARD_FFMPEG_AVCODEC_LIB "-l:libavcodec.so.60")
```

They were changed to version-independent development-library linker flags:

```cmake
set(ARD_FFMPEG_SWSCALE_LIB "-lswscale")
set(ARD_FFMPEG_AVUTIL_LIB "-lavutil")
set(ARD_FFMPEG_AVCODEC_LIB "-lavcodec")
```

These use the development link names provided by the installed FFmpeg development packages. This **does not** guarantee compatibility across FFmpeg major versions; compilation and runtime behavior must still be tested.

To reproduce the edit on the checkout, after reviewing the files:

```bash
cd /home/michael/src/remmina-ard-main

cp src/CMakeLists.txt src/CMakeLists.txt.bak
cp remmina/plugins/ard/CMakeLists.txt remmina/plugins/ard/CMakeLists.txt.bak

for file in src/CMakeLists.txt remmina/plugins/ard/CMakeLists.txt; do
    sed -i \
        -e 's/-l:libswscale\.so\.7/-lswscale/g' \
        -e 's/-l:libavutil\.so\.58/-lavutil/g' \
        -e 's/-l:libavcodec\.so\.60/-lavcodec/g' \
        "$file"
done
```

**Note:** `src/CMakeLists.txt` is the project source copy. `remmina/plugins/ard/CMakeLists.txt` is the copy in the generated Remmina source tree. The project's full `build.sh` recreates generated directories, so modifications under `remmina/` may be lost if that script is rerun. Maintain the patch in the original source or reapply it after regeneration.

## Building and checking the plugin

The troubleshooting build used the existing CMake build directory:

```bash
cd /home/michael/src/remmina-ard-main
cmake --build build --target remmina-plugin-ard -j"$(nproc)"
```

Check how the new plugin is linked:

```bash
ldd build/plugins/ard/remmina-plugin-ard.so | grep -E 'avcodec|avutil|swscale|not found'
```

A successful verification should show the host's available FFmpeg libraries with no `not found` lines. Also check for remaining hardcoded runtime names:

```bash
grep -RnE 'lib(avcodec|avutil|swscale)\.so\.[0-9]+' \
    src remmina/plugins/ard
```

**Avoid** symlinking incompatible major SONAME versions (such as `.so.7` to `.so.9`). Correct the build linkage instead.

## Installing the native plugin

The upstream project provides a user-local plugin directory:

```bash
mkdir -p "$HOME/.config/remmina/plugins"
cp build/plugins/ard/remmina-plugin-ard.so \
   "$HOME/.config/remmina/plugins/"
```

If a plugin is already installed, back it up before overwriting it. Run these user-local installation commands as the normal desktop user, not from a root-owned home environment.

Restart Remmina after replacement.

## GTK backend workaround

The Linux desktop session was reported as **Wayland**. To test the GTK X11 backend under the same desktop session, Remmina was launched with:

```bash
pkill remmina
GDK_BACKEND=x11 G_MESSAGES_DEBUG=remmina remmina
```

The user subsequently reported that the plugin works. This suggests keeping the X11 launch option available for this installation, but the transcript does not conclusively isolate it as the sole fix for the earlier black screen.

For ordinary use, if needed:

```bash
GDK_BACKEND=x11 remmina
```

## Debugging history

During testing, the following were observed:

- The initial native-plugin build failed because it linked against unavailable FFmpeg 6-era SONAMEs.
- The initial connection attempted encrypted media transport but reported `first decrypt FAIL`, `foreign ssrc/seq`, and `media starved` before stopping video.
- Later logs reported HEVC/H.265 frames being decoded and output with increasing picture-order counts, while the remote window was still black.
- Additional warnings included a cursor `inflate failed` message and a GTK `gtk_widget_get_display` assertion.
- After testing the X11 GTK backend, the user reported the plugin was working.

These warnings identify areas for future investigation if they recur; the transcript does **not** establish a precise source-level fix for SRTP, cursor decoding, or GTK drawing. No ARD media or renderer C source changes were documented.

## Items not yet confirmed

- Exact Ubuntu release and Remmina version on `smegol`.
- Whether the final plugin works without `GDK_BACKEND=x11`.
- Bidirectional clipboard behavior, including Unicode and large selections.
- Audio, multiple displays, reconnect behavior, and sustained performance.
- Whether the plugin can be built without modifications against a future upstream commit.

## Upstream

- Project: https://github.com/aczo/remmina-ard
- This README describes **local build adjustments**, not an upstream patch or official compatibility guarantee.
