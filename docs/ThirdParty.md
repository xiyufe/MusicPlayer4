### 1. FFmpeg

自编译的 ffmpeg 的版本为 `9.1` ，裁剪配置：
```
--disable-everything --disable-autodetect --disable-programs --disable-doc
--disable-gpl --disable-nonfree --disable-network --disable-avdevice
--disable-avfilter --disable-swscale --disable-iconv
--disable-zlib --disable-bzlib --disable-lzma --disable-sdl2
--enable-small --enable-shared --disable-static
--enable-swresample --enable-protocol=file
--enable-demuxer=mp3,flac,ogg,mov,aac,wav,aiff,ape,wv,asf,dsf,matroska,caf,w64,tta
--enable-decoder=mp3,mp3float,flac,vorbis,opus,aac,alac,ape,wavpack,wmav1,wmav2,wmapro,wmalossless,tta,ac3,eac3,dca,mp1,mp2,dsd_lsbf,dsd_lsbf_planar,dsd_msbf,dsd_msbf_planar,'pcm_*'
--enable-parser=mpegaudio,flac,aac,vorbis,opus,ac3,dca,wavpack
```

9.1 版本的源码不带 `DSDIFF demuxer`，不支持 `.dff`。

Windows端的位于 `third_party/ffmpeg-9.1-audio`；Android端的位于。

### 2. miniaudio

版本为 `0.11.26` 。

### 3. taglib

版本为 `2.3.2` 。

---

我们能播放什么音频：

| 容器/扩展名 | FFmpeg 解封装 + 解码 |
|---|---|
| `.mp3` `.mp2` | ✅ mp3 demuxer + mp3/mp3float/mp1/mp2 |
| `.aac`（ADTS） | ✅ aac demuxer + aac |
| `.flac` | ✅ flac | 
| `.ogg` `.oga` `.opus` `.spx` | ✅ ogg + vorbis/opus |
| `.m4a` `.mp4`（AAC / ALAC） | ✅ mov + aac/alac |
| `.wav` `.aiff` `.aif` | ✅ wav/aiff + pcm_* | `
| `.ape` `.wv` | ✅ ape/wv + ape/wavpack | 
| `.wma` `.asf`（wmav1/2/wmapro/wmalossless） | ✅ asf + wmav1/wmav2/wmapro/wmalossless | 
| `.tta`（TrueAudio） | ✅ tta + tta | `WITH_TRUEAUDIO` |
| `.dsf`（DSD） | ✅ dsf + dsd_* |
| `.mka` `.webm`（Matroska 音频，内部为 opus/vorbis/flac/aac 等） | ✅ matroska,webm + 对应解码器 |
| `.w64` `.caf` | ✅ 能播（pcm/aac/alac 等） |
| `.shn`（Shorten）、`.mod`/`.s3m`/`.it`/`.xm` | ❌ 无 demuxer/decoder |

