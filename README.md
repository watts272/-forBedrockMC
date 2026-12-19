# shader_host
整屏滤镜 .so：改写 eglSwapBuffers 的 GOT 槽，用 filter.vert/frag 做后处理（需 OpenGL ES 渲染）。
推送后 Actions 自动编译，产物 libshader_host.so（arm64-v8a）在 Artifacts。
使用：把 shaders/ 下两个文件复制到 /sdcard/Android/data/com.mojang.minecraftpe/files/ ，客户端加载 .so。
调试：adb logcat -s ShaderHost
