# 在 128 GB / MIUI 14（V14.0.9.0.TMYCNXM）的 Xiaomi Pad 6 Pro 上完成 v0.8.0 双系统安装

> 实战记录：2026-12-05 ~ 12-06，设备 liuqin（23046RP50C，128 GB，hwversion 16.9.0，CN），
> Android 侧为 **MIUI 14 / Android 13**（非作者验证过的 HyperOS OS2.0.6.0）。
> 结果：Ubuntu（本仓库 v0.8.0）从 boot_a 正常启动进入系统；Android 保留原厂 V14 boot 可随时切回。

本文档回答三个问题：**MIUI 14 起步会踩哪些官方文档没写的坑、每个坑的根因、以及最终可行的完整流程。**

---

## 0. TL;DR（照做即可）

1. 安装器本体照常跑（`--layout dual --rom-dir <V14 包> …`），布局 Android 16G / root 32G 成功。
2. **坑 1：官方 release boot 在这台机器上无限重启** → 根因是 128 GB 三星 KLUDG4UHGC-B0E1 UFS 在 HS-G4 死锁，需 PR#20 内核 + SLPI 禁用（见 §2）。
3. **坑 2：自己构建的 boot 写进 boot_a 后"约 5 秒静默弹回 fastboot"** → 与 [#45](https://github.com/yzddmr6/xiaomipad-6pro-mainline/issues/45) 完全一致，根因是 MIUI 14 时代的启动链拒绝加载未签名 boot。修法一条：

   ```bash
   fastboot --disable-verity --disable-verification flash vbmeta_a <V14原厂vbmeta.img>
   fastboot set_active a
   ```

4. **坑 3：作者构建脚本的 DTBO/DTB 计数门（44/14、symbols=1781）是 OS2.0.6.0 的数**，MIUI 14 提取出来是 **38 overlays / 11 base DTBs / union 1744 symbols**。用 V14 自己的数过门即可（见 §3）。

---

## 1. 为什么 release boot.img 直接能用、而自己构建的"弹回 fastboot"

`fastboot boot <img>`（RAM 路径）与"写进 boot_a 分区启动"是 ABL 的两条不同代码路径：
前者不做完整 AVB 校验，后者做。MIUI 14 固件下 vbmeta 链未打 disable 标志时，**分区路径会静默拒载任何非原厂签名的 boot**——表现就是黑屏约 5 秒回 fastboot，`fastboot getvar slot-unbootable` 变 `a:yes`。

作者机器"没这个问题"是因为安装器在 dual 流程里把 **OS2.0.6.0 的 vbmeta_a/vbmeta_system_a 一并写入了**（启动链整体换代）。从 MIUI 14 起步且不打算全量刷 OS2 时，必须手动补这一刀：

```bash
# vbmeta.img 取自本机对应的 V14.0.9.0.TMYCNXM 原厂线刷包 images/
fastboot --disable-verity --disable-verification flash vbmeta_a vbmeta.img
```

注意 `--disable-verity --disable-verification` 两个都要：只写 vbmeta 不带 flag 无效。写完后原厂 V14 boot（切回 Android 用）与自制 boot 都能从分区启动。

> 佐证：issue #45 的第 3 步用了同样命令后 "boot_a 能启动 Ubuntu"；其第 2 步现象（约 5 秒回 Fastboot、RAM 启动正常）与本记录逐字吻合。

## 2. 128 GB UFS 死锁与 SLPI（Ubuntu 侧无限重启的真正根因）

- 症状：官方 release boot 能加载、earlycon 有输出，随后整机复位循环。
- 根因：128 GB 机型三星 KLUDG4UHGC-B0E1 在 HS-G4 gear 上的死锁（PR#20），叠加 SLPI 启动触发无日志复位（#10，hwversion 16.9.0 同样命中）。
- 处置（双保险）：
  1. **内核**：用 PR#20（gear cap HS-G3）重编 boot。构建时把 `build-bootimg.sh` 的 OS2 计数门改成本机 V14 数（§3），其余流程不变。
  2. **SLPI**：往 rootfs 写空文件 `/etc/liuqin-slpi-disabled`（0644，PR#44 语义）；同时在 bootargs 里加 `qcom_q6v5_pas.slpi_auto_boot=0`，让 remoteproc 阶段就不拉起 SLPI。

验证方法：boot 后串口/earlycon 应看到 init 一路走到 switch_root，不再有复位。

## 3. 用 MIUI 14 原厂镜像过 ABL DTBO 符号门

`tools/lib/build-bootimg.sh` 的三道计数（44 overlays / 14 base DTBs / expect-symbols 1781）来自作者对 OS2.0.6.0 提取结果，**不是协议常数**。
本机从 V14.0.9.0.TMYCNXM 的 `dtbo.img` + vendor_boot DTB 提取后：

| 项 | OS2.0.6.0（作者） | MIUI 14 V14.0.9.0（本机） |
|---|---|---|
| dtbo entry overlay 数 | 44 | **38** |
| vendor_boot base DTB 数 | 14 | **11** |
| `__symbols__` 并集 | 1781 | **1744** |

操作：复制一份 `build-bootimg.sh`，把三处计数改为 38/11/1744（以 `abl-symbols.py` 实际输出为准），
再以 `STOCK_OVERLAY_DIR=<V14 dtbo 目录> STOCK_BASE_DIR=<V14 dtb 目录>` 走原流程。
sink 注入逻辑（absorbing sink、DTB v2 header、GKI vendor_boot DTB 剥离）对 V14 同样成立，无需改动。

注意：overlay 文件在 `abl-symbols.py` 眼里必须叫 `entry.<N>`（无 `.dtbo` 后缀），脚本的 find 正则也只匹配无后缀名——建一个无后缀副本目录即可。

## 4. 实操环境备忘

- **进 RAM installer**：`fastboot boot installer.img`，主机侧 `telnet 192.168.7.2 2323`（busybox 壳）。
  RAM 内 UFS 各 LUN 默认只读；写分区前需先清 ro 标志（对目标 LUN 做 delete+SCSI rescan 可刷新，注意别误写 `device/delete` 到别的 LUN）。
- **TWRP**：本机 recovery_a 已刷 TWRP，`adb reboot recovery` 进入；root adb + dd 可用。
  注意小米 ABL 不允许 `fastboot boot twrp.img`（Bad Buffer Size），别在这条路上耗时间。
- **大文件进 RAM 壳**：telnet 通道塞 base64 极慢且脆，用 `busybox nc -l -p PORT > file` + 主机连接推流。
- **boot 分区 192 MiB**：自制镜像写 boot_a/boot_b 前零填充到 201326592 字节（liuqin-switch 按整分区哈希识别）。
- **switch store**：换了 boot 镜像后要同步 `var/lib/liuqin/switch/ubuntu/{boot.img,SHA256SUMS}` 与 `state.json` 的 `boot_sha256`，否则 `liuqin-switch verify` 报错。
- **回滚**：原厂 V14 boot 备份 + `fastboot flash boot_a <V14 boot>` 即回 MIUI；persist/bluetooth_a（含 MAC/校准）务必提前备份。

## 5. 与官方前提的差异总结

| 项 | 官方验证路径 | 本记录（MIUI 14 起步、不刷 OS2） |
|---|---|---|
| Android 侧 | OS2.0.6.0 + KernelSU 补丁 boot | V14.0.9.0 原厂 boot（无 root，切换靠 fastboot/TWRP 或后补 KernelSU） |
| vbmeta | 安装器随 ROM 写入 | **手动 `--disable-verity --disable-verification`** |
| boot 构建输入 | OS2 DTBO/DTB | V14 DTBO/DTB（38/11/1744） |
| 128 GB UFS | 未实测 | PR#20 内核 + SLPI 双保险，已验证可进系统 |

建议上游把 §1 的 vbmeta 步骤写进 INSTALL-TESTING 的非 OS2 起步路径（#45 的建议一致），并把计数门改为按输入目录自动探测。
