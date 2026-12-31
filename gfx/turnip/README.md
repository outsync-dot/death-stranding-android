# Our Turnip driver

Mesa 26.3.3 with `ds-turnip.patch`, for Adreno 740 (Snapdragon 8 Gen 2) and Adreno 840 (Snapdragon 8 Elite Gen 5). Android 13 or newer.
It is a separate download under Releases (`DS-Turnip-26.3.3-1.zip`), not part of the app. In the app: **Settings > Vulkan driver > Import Vulkan driver**.

What the patch changes:
- shaders keep fewer values alive at once when registers run out, instead of spilling them to memory (large blur shaders)
- dot products read their weights straight from constant memory (Adreno 740)
- very small compute groups run several at a time, where the result is provably the same
- Adreno 840: more revisions of the chip are recognised, and screen buffers are not compressed (the picture was scrambled)
- environment switches to turn single changes off or tune them: `DS_WAVE`, `DS_DPC`, `DS_MERGE`, `DS_PRESS`, `DS_WSI_LINEAR`; `DS_PASSCLEAN=1`
  (off by default) writes the shader cache back at every render pass switch

## Build
```sh
curl -LO https://archive.mesa3d.org/mesa-26.3.3.tar.xz && tar xJf mesa-26.3.3.tar.xz && cd mesa-26.3.3
patch -p1 < ../ds-turnip.patch
meson setup build --cross-file android.ini --buildtype=release -Dplatforms=android -Dplatform-sdk-version=33 -Dandroid-stub=true \
  -Dandroid-strict=false -Dandroid-libbacktrace=disabled -Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl \
  -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dzstd=disabled \
  -Dvideo-codecs= -Dcpp_rtti=false
ninja -C build src/freedreno/vulkan/libvulkan_freedreno.so
```
`android.ini` (next to this file) is a meson cross file for the NDK (27.3.13750724, aarch64, API 33). Mesa is under the MIT licence, and so is this patch.
