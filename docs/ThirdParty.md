### 1.FFmpeg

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

### miniaudio

miniaudio 版本为 `0.11.26` 。