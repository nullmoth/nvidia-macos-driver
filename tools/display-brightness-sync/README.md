# 外接显示器亮度滑块 · External display brightness slider

NVRMFB 为支持 DDC/CI 的外接屏提供原生亮度调节。如果键盘调光后，控制中心或系统设置的滑块短暂回跳，可为这块屏单独启用登录组件。组件在一组亮度通知结束时读取系统目标并同步滑块，只订阅选中的显示器 UUID。

在已登录的图形会话中打开终端，进入解压后的 `pkgroot`。第一条命令列出屏幕名称和 UUID。执行第二条时，请将占位符替换为目标屏的 UUID。

```sh
./Optional/Display-Brightness-Sync/install.sh --list
./Optional/Display-Brightness-Sync/install.sh DISPLAY-UUID
```

用同一命令指定另一块屏可更换目标。移除组件后，驱动仍提供面板 DDC/CI 亮度调节。

```sh
./Optional/Display-Brightness-Sync/install.sh --remove
```

The framebuffer supplies native brightness control on supported DDC/CI monitors. If the slider moves back after pressing a brightness key, run the commands above from the extracted `pkgroot` as the logged-in desktop user. Select the UUID of the affected display. The optional agent runs at login and follows that display across reconnections. The release package contains a prebuilt Intel executable. Run the installer with a new UUID to change the target or use `--remove` to uninstall the agent.
