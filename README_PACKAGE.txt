RIG-Arm 定制源码包
=================
1) 本包不含 build/ 和 managed_components/（后者是 ESP-IDF 组件管理器自动拉取的，约 700MB）。
   首次编译前需要：
       Windows: D:\arm\rig_build.bat set-target esp32s3
       或:      idf.py set-target esp32s3    (会自动 reconfigure 并拉取组件)
2) 组件拉取后，用 patches/gfx_anim.c 覆盖：
       managed_components/espressif2022__esp_emote_gfx/src/widget/gfx_anim.c
   这是我们为「切换表情不闪黑屏」打的补丁（详见 CHANGES_ARM.md 1.8 节）。
3) 板型要选 RIG-Arm：sdkconfig 里 CONFIG_BOARD_TYPE_ARM=y（本包已带 sdkconfig）。
4) 完整改动说明见 CHANGES_ARM.md；一键补丁见 rig_omni_arm_mods.patch。
