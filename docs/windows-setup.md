# Windows 上安装 ESP-IDF v5.4 并烧录 esp32-iap2loc

面向 Windows 的完整步骤：装驱动 → 装 ESP-IDF → 编译 → 烧录 → 第一次连接。命令都在 ESP-IDF 自带的终端里运行。

---

## 1. 装 USB 串口驱动，找到 COM 口

开发板上是 CP2102 或 CH9102 的 USB-TTL 芯片，Windows 可能需要手动装一次驱动。

| 芯片 | 驱动 | 下载 |
| --- | --- | --- |
| CP2102 | Silicon Labs CP210x VCP | 搜 “CP210x Universal Windows Driver”（Silicon Labs 官网） |
| CH9102 | 沁恒 CH343SER（CH9102 属于 CH343 系列） | 搜 “CH343SER” 或 “CH9102 驱动”（wch.cn 官网） |

装好后用数据线（不是只能充电的线）把板子插到电脑：

1. 右键「此电脑」→「管理」→「设备管理器」。
2. 展开「端口 (COM 和 LPT)」，应能看到类似 `Silicon Labs CP210x ... (COM5)` 或 `USB-SERIAL CH9102 (COM5)`。
3. 记下这个 **COMx**（下面烧录要用）。看不到就换根数据线、换个 USB 口，或确认驱动装成功。

---

## 2. 安装 ESP-IDF v5.4（用官方安装器，最省事）

1. 打开 Espressif 的下载页：<https://dl.espressif.com/dl/esp-idf/>
2. 下载 **ESP-IDF Installer**（选 **Offline** 离线版更稳），版本选 **v5.4**（和本项目一致，用 5.4.x 都行）。
3. 运行安装器，基本一路「下一步」。它会自动装好：Python、Git、交叉编译工具链、以及开始菜单里的快捷方式。
   - 安装路径别带中文或空格（默认 `C:\Esp\` 或 `C:\Users\<你>\esp` 都可以）。
   - 如果中途让装 Python/Git，允许即可。
4. 装完后，开始菜单里会多出 **“ESP-IDF 5.4 PowerShell”** 和 **“ESP-IDF 5.4 CMD”**。**以后所有 `idf.py` 命令都在这个终端里跑**（它会自动加载好环境变量）。普通的 PowerShell 里 `idf.py` 用不了。

> 想用 VS Code 的也可以装「Espressif IDF」扩展，图形化编译烧录；但下面按命令行写，最通用。

---

## 3. 准备项目

项目已经在 `E:\Claude\esp32-iap2loc`。两个 MFi 文件也已经放进 `main\`（`identity.pk8`、`certificate.p7b`），构建时会自动嵌入。

打开 **“ESP-IDF 5.4 PowerShell”**，切到项目目录：

```powershell
cd E:\Claude\esp32-iap2loc
```

---

## 4. 选芯片、（可选）改配置

第一次先指定目标芯片为 esp32（初代，带经典蓝牙）：

```powershell
idf.py set-target esp32
```

需要改 Wi-Fi 名/密码、初始坐标等再打开图形配置（不改也能用默认）：

```powershell
idf.py menuconfig
```

- `iAP2 accessory → Wi-Fi console`：热点 SSID/密码（默认 `iap2loc` / `iap2loc12345`）。
- `iAP2 accessory → Location`：初始坐标（之后在网页里改即可）。
- 配置界面用方向键移动、回车进入、`S` 保存、`Q` 退出。

---

## 5. 编译 + 烧录 + 看日志

把 `COM5` 换成你第 1 步记下的端口，一条命令搞定编译、烧录、串口监视：

```powershell
idf.py -p COM5 flash monitor
```

- 第一次编译会花几分钟。
- 看到 `Connecting....` 后开始写入；这款板子支持自动下载，一般不用手动按键。
- 烧完会自动进入监视，刷出启动日志。**退出监视按 `Ctrl + ]`**。

如果 `Connecting...` 一直失败：烧录开始时**按住板子的 BOOT 键**，出现 `Connecting` 后再松开；或降低波特率：

```powershell
idf.py -p COM5 -b 115200 flash monitor
```

想从头清空芯片再烧（遇到奇怪问题时）：

```powershell
idf.py -p COM5 erase-flash
```

---

## 6. 第一次连接 iPhone

1. 启动日志里应能看到：`bluetooth up as "iap2-esp32" (XX:XX:..)`、以及 `SoftAP "iap2loc" ... http://192.168.4.1/`。
2. 手机/电脑连上 Wi-Fi 热点 **iap2loc**（密码 `iap2loc12345`），浏览器打开 **http://192.168.4.1/**。
3. iPhone 打开 **设置 → 蓝牙** 停在该页面；在网页「设备」卡片点「扫描附近设备」，约 10 秒后在列表里点你的 iPhone 旁「选择」（也可手填 MAC）。
4. 串口会打印一个 6 位配对码，iPhone 上弹出相同数字，点「配对」。
5. 日志依次出现 `IdentificationAccepted` → `MFi P-256 identity loaded` → `AuthenticationSucceeded` → `0xFFFA subscription` → `tx 0xFFFB ...` 就表示定位在发了。
6. 在网页填坐标（可选「高德 GCJ-02」自动转 WGS-84）点「应用定位」，再按 README 的「在设备上切换定位源」操作，iPhone 地图蓝点就会移动。

---

## 7.（可选）调好之后关掉 Wi-Fi 网页

网页主要是用来**第一次调试**的。设备和坐标都定下来后，可以关掉 Wi-Fi 热点，省内存、少一个对外的服务。

### 先把设置「固化」到 menuconfig

网页里设的**设备 MAC** 和**坐标**存在 NVS 里。普通 `idf.py flash` 不会清 NVS，所以关掉 Wi-Fi 后照样连原来的 iPhone、发原来的坐标。但一旦执行过 `erase-flash`，NVS 会被清空、回退到 menuconfig 的默认值。稳妥起见，关 Wi-Fi 之前先把这两样填进 menuconfig。

打开图形配置：

```powershell
idf.py menuconfig
```

**基本操作**（记住这几个键就够）：

- `↑` `↓` 移动光标
- `Enter`：进入带 `--->` 的子菜单，或打开某项的输入框
- 输入框里：退格删掉旧值 → 打字输入新值 → `Enter` 确认
- `Esc`：返回上一级
- `S` 保存；`Q` 退出（会问是否保存，按 `Y`）
- 找不到某项时按 `/` 搜索，输入如 `IAP2_PEER_MAC`，它会显示该项在哪个菜单、当前值是多少

**填设备 MAC：**

1. 主菜单里找到 `iAP2 accessory  --->`，按 `Enter` 进去。
2. 找到 `() iPhone Bluetooth MAC (optional initial value)`，按 `Enter`。
3. 输入框里打进 iPhone 的 MAC，例如 `A1:B2:C3:D4:E5:F6`（网页「设备」卡片里显示的那个），`Enter` 确认。

**填坐标**（仍在 `iAP2 accessory` 菜单里）：

4. 往下找到 `Location  --->`，按 `Enter` 进去。
5. `() Initial target latitude (WGS-84 degrees)` → `Enter` → 打纬度（如 `31.2271`）→ `Enter`。
6. `() Target longitude (WGS-84 degrees)` → `Enter` → 打经度（如 `121.4681`）→ `Enter`。
7. （可选）`(0) Target altitude (metres)` → `Enter` → 打海拔整数，没有留 `0`。
8. `Esc` 返回。

> 纬度、经度是两个独立的框，分开填。值用**网页上「当前坐标 (WGS-84)」显示的那组**——必须是 WGS-84，不是高德 GCJ-02（网页已换算好，直接抄）。

**保存退出：** 连按 `Esc` 回主菜单，按 `Q`，提示保存按 `Y`。

烧录后想确认填对没有：看串口日志里的 `connecting to chosen peer XX:XX:...` 和 `target 31.227100, 121.468100 ...` 两行，对上就说明生效了。

### 关掉网页

同样在 `menuconfig` 里：`iAP2 accessory → Wi-Fi console`，把 **`[*] Serve the Wi-Fi web console`**（`CONFIG_IAP2_WIFI_ENABLE`）用空格键取消成 `[ ]`。`S` 保存、`Q` 退出，然后重新烧录：

```powershell
idf.py -p COM5 flash monitor
```

### 关掉后的影响

- 不再开热点、不再有网页，省下 Wi-Fi + HTTP 的内存。
- 坐标和设备都固定了；想再改就得重新打开 `Serve the Wi-Fi web console` 或改 menuconfig 重新烧录。**所以先用网页调到满意、确认连通，再关。**
- 收藏列表仍在 NVS 里，但没网页就用不上了。

一句话：**先用网页调好 → 把 MAC 和 WGS-84 坐标抄进 menuconfig → 关掉 `Serve the Wi-Fi web console` → 重新烧录。**

---

## 8. 常见问题

| 现象 | 处理 |
| --- | --- |
| 设备管理器看不到 COM 口 | 换数据线（别用只充电的线）/ 换 USB 口 / 确认 CP210x 或 CH343 驱动装好 |
| `idf.py` 提示找不到命令 | 没在 “ESP-IDF 5.4 PowerShell/CMD” 里跑；用开始菜单那个快捷方式 |
| `Connecting...` 失败 | 烧录开始时按住 BOOT 键；或加 `-b 115200`；或换线换口 |
| 串口日志 `cannot parse identity.pk8` | 你的 `identity.pk8` 不是标准 PKCS#8 DER 的 P-256 私钥，认证过不去（和硬件无关） |
| 启动报 heap/内存不足 | Wi-Fi+蓝牙同开较吃 RAM，`menuconfig` 里关掉 `Wi-Fi console`，或改分区表 |
| 监视乱码 | 波特率不对，本项目用默认 115200；`idf.py monitor` 会自动用对 |

> 提示：Docker 里的 `idf.py` **只能编译、不能烧录**（访问不到 Windows 的 COM 口）。烧录必须用本机安装的 ESP-IDF。
