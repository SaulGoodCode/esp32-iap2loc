# esp32-iap2loc

找到 iPhone、SDP 查服务、建立 RFCOMM 连接、iAP2 链路协商、配件识别（`0x1D01`）、MFi 认证（`0xAA01` 证书与 `0xAA03` P-256 签名），以及按 iPhone 的订阅周期持续推送定位 NMEA（`0xFFFB` 的 GGA/RMC）。另带一个 Wi-Fi 热点网页：扫描并选择要连的蓝牙设备（或手填 MAC），随时输入坐标，保存多个坐标并一键切换。

## 硬件

**必须使用初代 ESP32**（ESP32-D0WD / WROOM-32 / PICO-D4 等）。iPhone 的 iAP2 走经典蓝牙 BR/EDR；而 ESP32-C3、C6、S3（市面上大多数 “SuperMini” 板子）只有 BLE，无法使用。

## 目录结构

```text
components/iap2/          与平台无关的协议核心（主机上也能编译）
  iap2_link.c             链路层：检测标记、SYN 协商、序号/确认、EAK、重传（移植自 Iap2Link.cs）
  iap2_csm.c              控制会话消息与参数的编解码（移植自 Csm.cs）
  iap2_identification.c   0x1D01 识别信息：配件身份、蓝牙传输组件 17、定位组件 22（移植自 Identification.cs）
  iap2_mfi.c              MFi 3.0 认证：P-256 ECDSA 签名、低 S 规范化（mbedTLS，移植自 MfiSigner.cs）
  iap2_nmea.c             GGA/RMC NMEA 语句编码（移植自 Nmea.cs）
  iap2_session.c          配件逻辑：识别、认证、解析 0xFFFA 订阅并按周期推送 0xFFFB（对应 LocationSession.cs）
  iap2_port.c             日志、时钟、递归锁（ESP-IDF / 主机两套实现）
main/
  bt_transport.c          GAP（配对、查询）、SDP 查找、SPP(VFS) 客户端
  net_ui.c                Wi-Fi SoftAP + HTTP 控制台 + 收藏（存 NVS）
  www/index.html          控制台网页（嵌入固件）
  app_iface.h             网页任务与主任务之间的加锁接口
  main.c                  应用状态机：找设备 → SDP → 连接 → 链路 → 断线重连；坐标分发
  Kconfig.projbuild       menuconfig 里的 “iAP2 accessory” 菜单
test/host/test_iap2.c     链路层与 CSM 的主机单元测试（模拟 iPhone 一侧）
```

## 编译与烧录

需要 ESP-IDF **v5.4** 或更新版本（`esp_sdp_api.h` 和 `esp_bluedroid_init_with_cfg` 在旧版本里不存在）。

> Windows 从零开始（装驱动、装 ESP-IDF、第一次烧录）的完整步骤见 [docs/windows-setup.md](docs/windows-setup.md)。

```powershell
idf.py set-target esp32
idf.py menuconfig        # 可选：iAP2 accessory → iPhone MAC / 名称过滤
idf.py -p COM5 flash monitor
```

没有本地 IDF 时可以用 Docker 只编译、不烧录：

```powershell
docker run --rm -v "${PWD}:/project" -w /project espressif/idf:v5.4.1 idf.py build
```

## 主机单元测试

```powershell
docker run --rm -v "${PWD}:/project" -w /project/test/host espressif/idf:v5.4.1 bash -c "gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I../../components/iap2/include test_iap2.c ../../components/iap2/iap2_*.c -o /tmp/t && /tmp/t"
```

## 第一次连接

1. 打开 iPhone 的 **设置 → 蓝牙** 并停留在这个页面，这样 iPhone 才能被搜到。
2. 选择要连的设备（二选一）：
   - **网页选**（推荐）：连上 ESP32 的 Wi-Fi 热点，打开 http://192.168.4.1/，在「设备」卡片点「扫描附近设备」，约 10 秒后在列表里点你 iPhone 旁边的「选择」；也可以直接手填 iPhone 的蓝牙 MAC 再点「连接」。
   - **自动**：不选的话，ESP32 会自动连第一台搜到的「手机」类设备。
3. 发起 RFCOMM 连接时会触发配对。串口会打印 `pairing code 123456`，iPhone 上弹出同样的数字，点 **配对**。
4. 预期日志：

   ```text
   I (…) app: iAP2 service on RFCOMM channel N
   I (…) app: rfcomm connected to XX:XX:…
   I (…) iap2_link: marker exchanged, negotiating
   I (…) iap2_link: peer SYN: outstanding=… max_len=… timeout=…
   I (…) iap2_link: link ready
   I (…) iap2_session: rx 0x1D00 StartIdentification
   I (…) iap2_session: tx 0x1D01 IdentificationInformation (… bytes) as "iAP2 Loc XXXX" serial LC…, BT …
   I (…) iap2_session: rx 0x1D02 IdentificationAccepted
   I (…) iap2_mfi: MFi P-256 identity loaded
   I (…) iap2_session: tx 0xAA01 AuthenticationCertificate (… bytes)
   I (…) iap2_session: tx 0xAA03 AuthenticationChallengeResponse (challenge 32 B → signature 64 B)
   I (…) iap2_session: 0xAA05 AuthenticationSucceeded …
   I (…) iap2_session: 0xFFFA subscription: GGA=on(1000ms) RMC=on(1000ms)
   I (…) iap2_session: tx 0xFFFB #1 for 31.230400,121.473700
   I (…) app: link=normal … auth=1 sub=1 fixes=12
   ```

   认证通过后，iPhone 发 `0xFFFA` 订阅定位，ESP32 随即按订阅周期持续发送 `0xFFFB`（GGA/RMC）。然后按下面「在设备上切换定位源」的步骤，iPhone 地图里的蓝点就会落到设定坐标上。

   如果识别被拒（`0x1D03`），日志会逐个列出被拒参数并附排查提示；如果认证失败（`0xAA04`），多半是证书或私钥不配套。

配对成功后设备会进入绑定列表，以后上电会直接连接。在 iPhone 上 “忽略此设备” 之后，要在 menuconfig 里打开 `Forget all bonded devices at boot` 清除旧的配对，或者执行 `idf.py erase-flash`。

## 路线图

| 步骤 | 内容 | 参考源码 |
| --- | --- | --- |
| 1 ✅ | SDP + RFCOMM + 链路层协商 | `Transport/BtRfcommTransport.cs`、`Protocol/Iap2Link.cs` |
| 2 ✅ | 应答 `0x1D01 IdentificationInformation`（含蓝牙传输组件 param 17 与本机 MAC） | `Protocol/Identification.cs`、`AccessoryProfile.cs` |
| 3 ✅ | MFi 3.0 认证：`0xAA01` 证书，`0xAA03` 为 P-256 ECDSA 签名（mbedTLS，低 S 规范化） | `Protocol/MfiSigner.cs` |
| 4 ✅ | 处理 `0xFFFA` 订阅，按周期发送 `0xFFFB` NMEA GGA/RMC | `Protocol/LocationSession.cs`、`Nmea.cs` |
| 5 ✅ | Wi-Fi 热点网页：输入坐标、保存多个收藏一键切换、存 NVS | `Web/` |
| — | 地图选点（现在手填经纬度）、路径模式（沿折线移动）、随机偏移、NTP 校时等增强 | `Protocol/RoutePath.cs`、`Web/index.html` |

## 配件身份

在 menuconfig 的 `iAP2 accessory → Accessory identity (0x1D01)` 中设置。默认值与 iap2loc 相同：

- 名称 `iAP2 Loc XXXX`，型号 `Loc1,1`，厂商 `carplay-loc`，固件 `0.1.0`，硬件 `1.0`。
- 序列号每次开机重新生成，格式为 `LC` + 12 位随机十六进制，取自硬件随机数。名称末尾的 4 位跟随序列号。关闭 `New random serial on every boot` 后，固定使用 `LOC000000001`。
- 蓝牙传输组件（group 17）里填的是 **ESP32 自己的真实蓝牙地址**。catgo 要求手动填写安卓手机的 MAC，正是因为这个地址必须和实际连接 iPhone 的设备一致。ESP32 可以直接读取自己的地址，所以不需要手动填。

主机测试会把生成的 `0x1D01` 字节与参考字节逐字节比对。参考字节由一份独立的 Python 实现生成，按 catgo 的 `Wire.identification()` 编写。

## 设定坐标（Wi-Fi 网页）

ESP32 开机后会广播一个 Wi-Fi 热点（默认 SSID `iap2loc`、密码 `iap2loc12345`，在 menuconfig 的 `Wi-Fi console` 里改）。用手机或电脑连上这个热点，浏览器打开 **http://192.168.4.1/**，就能：

- **选设备**：点「扫描附近设备」列出周围蓝牙设备（iPhone 会带 📱 标记），点「选择」连接；也可手填 MAC；点「恢复自动」回到自动选第一台 iPhone。选定的设备存 NVS，下次开机直接连。连接中点扫描会先断开再扫描。
- 选坐标系：**高德 GCJ-02** 或 **GPS WGS-84**。选 GCJ-02 时，从高德地图直接复制的经纬度即可，网页会自动换算成 WGS-84（输入框下方实时显示换算结果）。
- 填入纬度 / 经度 / 海拔，点「应用定位」立即生效（无需重新烧录）。
- 给坐标起个名字，点「保存到收藏」，最多存 8 个。
- 在收藏列表里点「切换」一键应用，点「删除」移除。
- 顶部显示连接状态、当前坐标和已发送帧数（每 2.5 秒刷新）。

当前坐标和收藏都存在 NVS，断电不丢。下次开机直接用上次应用的坐标。连着 iPhone 时在网页上切换坐标，蓝点会随下一帧移动；如果没立即生效，按下面「在设备上切换定位源」操作。

设备内部一律用 **WGS-84**（和 GPS 一致）。网页支持直接输入高德的 **GCJ-02** 并自动换算成 WGS-84：换算用标准的 eviltransform 偏移算法的迭代逆变换（误差 sub-毫米），中国境外的坐标按原值不转换。保存的收藏和「当前坐标」显示的都是换算后的 WGS-84。只发送 GGA 和 RMC 两种语句，GGA 里的定位质量固定为 1、卫星数 8、HDOP 1.0，与上游一致。

> Wi-Fi 和经典蓝牙共用一个 2.4 GHz 射频（软件共存），低速定位 + 偶尔的网页请求没问题，但别指望同时跑高带宽。不想要网页可在 menuconfig 的 `Wi-Fi console` 里关掉，坐标则回退到 menuconfig 里填的初始值或上次保存的值。

### Wi-Fi 共存的内存注意

同时开 Wi-Fi、经典蓝牙、mbedTLS 和 HTTP 服务，固件已占用约 1.26 MB（`single app large` 分区还剩约 18%）。RAM 也比较吃紧，还没在真机上验证过运行时占用；如果开机报内存不足，可以关掉网页（省下 Wi-Fi + HTTP），或自定义分区表。

### 在设备上切换定位源

发送定位后，按上游 README 的步骤让 iPhone 采用 iAP2 的定位（iOS 26 及以上尤其需要刷新定位缓存）：

1. **关闭 Wi-Fi、数据流量和定位服务**，等十秒后重新打开定位服务——此时不要开 Wi-Fi。
2. **打开「地图」**，确认蓝点落到设定坐标上，而不是设备实际位置。
3. **打开 Wi-Fi，但先不要开数据流量**，等定位稳定后再开数据流量。

反复几次仍不生效时，**关闭 Wi-Fi、数据流量和定位服务并重启 iPhone**，重连蓝牙重新设坐标后，从第 2 步再来一遍。

## MFi 认证材料

第 3 步需要你自己合法取得的两份文件：

| 文件 | 格式 |
| --- | --- |
| `identity.pk8` | PKCS#8 DER 编码的 P-256 私钥 |
| `certificate.p7b` | PKCS#7 配件证书链（原样发送，不解析） |

把这两份文件放到 `main/` 目录下（`main/identity.pk8`、`main/certificate.p7b`），然后重新 `idf.py build`。构建脚本检测到它们就会嵌入固件；缺失时固件照常编译，但到认证一步会被 iPhone 断开。两种情况 CMake 都会打印一行说明。

- 私钥只在设备本地使用：开机时读入 mbedTLS，用来对 iPhone 的挑战值签名，**不会被打印或外传**。
- `*.pk8`、`*.p7b` 和 `identity/` 已写进 `.gitignore`，不要把它们提交进仓库。
- ⚠️ **嵌入固件 = 任何拿到固件的人都能从 `.bin` 里读出私钥。** 这对自用的学习项目可以接受，但不要分发这个 `.bin`。想更安全可改为写入加密的 NVS 分区，这里为简单起见直接嵌入。

签名实现（`iap2_mfi.c`）与 `MfiSigner.cs` 一致：挑战值当作摘要直接用 P-256 ECDSA 签名，再把 `s` 规范化到不大于群阶的一半（低 S），输出 64 字节的 `r‖s`。主机测试里用一把**临时生成的**测试密钥（不是你的）做了签名→验签往返，确认签名有效且为低 S。

## 与 C# 原版的差异

链路层尽量逐字节保持一致，只有两处有意改动（代码里标了 `DIFF:`）：

- **EAK 回绕**：原版用 `int` 计数缺失的序号，序号跨过 255 时循环不会结束。这里改为 `uint8_t` 计数。
- **重复包**：收到重复包时重新发一次 ACK，而不是不做回应，避免对端一直重传。

## 排查

| 现象 | 检查方向 |
| --- | --- |
| `no phone found` 一直重试 | iPhone 是否停留在 设置 → 蓝牙 页面；或在网页「扫描」后手动选设备 |
| 扫描列表里看不到 iPhone | iPhone 要停留在 设置 → 蓝牙 页面才可被发现；多扫几次；也可直接手填 MAC |
| 网页点扫描没反应 / busy | 连接中（connecting/sdp）时会忽略扫描；连上后点扫描会先断开再扫，稍等即可 |
| SDP 两次都找不到服务（`did not publish the iAP2 service`） | 看日志里的 `sdp search status`。可以试着在 menuconfig 里固定 RFCOMM 通道号来绕过 SDP |
| `rfcomm connect failed` | 配对被拒绝或超时；iPhone 屏幕需要解锁 |
| 链路 `detect timed out` | iPhone 没有回应检测标记，说明连到的通道不是 iAP2 服务 |
| `identification rejected` 且列出 param 17 | 蓝牙传输组件有问题，按日志里的提示排查；MAC 应与 `bluetooth up as …` 一行显示的地址一致 |
| `cannot parse identity.pk8` | 私钥不是标准 PKCS#8 DER 的 P-256 格式，可用 `openssl pkcs8` 转换 |
| `0xAA04 AuthenticationFailed` | 证书与私钥不配套，或材料无效 |
| 日志出现 `no MFi identity embedded` | `main/` 下没有放 `identity.pk8` 和 `certificate.p7b` |
| 日志显示 `fixes=` 在增长，但地图蓝点没变 | iOS 多源定位融合，按「在设备上切换定位源」操作；iOS 26+ 需刷新定位缓存 |
| `subscribed, but no target coordinate is set yet` | 目标经纬度超出范围没设成功，看启动日志里的 `out of range` |
| 连不上 Wi-Fi 热点 | 确认 menuconfig 里 `Wi-Fi console` 已开；密码要 ≥ 8 位，否则变成开放网络 |
| 网页打不开 192.168.4.1 | 确认已连上 ESP32 的热点（不是家里的 Wi-Fi）；部分系统需关掉「无网络时自动切换」 |
| 开机 heap/内存报错 | Wi-Fi + 蓝牙 + mbedTLS 同时开较吃 RAM，在 menuconfig 关掉 `Wi-Fi console`，或改用自定义分区表 |

## 许可与致谢

本项目是 [iap2loc](https://github.com/D1ngtalk/iap2loc)（GPL-3.0）的衍生作品，因此同样遵循 **GPL-3.0**，完整条款见 [LICENSE](LICENSE)。分发二进制时须履行 GPL-3.0 的许可证与源码提供义务。  

**免责声明**：本项目仅用于在**自有设备**上做协议学习与合规测试。MFi 认证材料须由使用者自行合法取得，本仓库不含、也不应提交这些文件。不要将定位伪造用于欺诈、作弊或违反任何服务条款的场景；使用者自行承担相应责任。
