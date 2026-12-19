# shader_host

整屏滤镜 .so：hook eglSwapBuffers，用 shaders/filter.vert + filter.frag 做后处理。

## 编译
推送到 GitHub 后，Actions 自动编译，产物在 Artifacts 里（libshader_host.so，arm64-v8a）。

## 使用
1. 把 shaders/filter.vert、shaders/filter.frag 复制到
   /sdcard/Android/data/com.mojang.minecraftpe/files/
2. 用客户端加载 libshader_host.so（游戏需使用 OpenGL ES 渲染）。
3. 调试：adb logcat -s ShaderHost

参数在 filter.frag 顶部的 #define，修改后重启游戏生效。
