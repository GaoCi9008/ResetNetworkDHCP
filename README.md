# ResetNetworkDHCP

在「静态 IP」和「DHCP（自动获取）」之间一键切换的 Windows 小工具：重置前自动备份当前静态 IP，需要时一键恢复，不用再反复打开「网络适配器属性」手动填写。**纯 C 编写，启动毫秒级，单文件 62KB，无任何运行时依赖。**

> **灵感来源**：做网络项目时经常要手动给网卡配置静态 IP；项目做完回寝室，又得改回 DHCP 才能连上校园网；第二天到工作室，又要把那套静态 IP 手动设回去……每次都要翻好几层设置窗口、敲一长串 `netsh` 命令，干脆写了这个小工具。

## 特性

- **一键重置为 DHCP**：把网卡恢复成自动获取 IP / DNS（IPv4 地址、IPv4 DNS、IPv6 DNS、IPv6 自动配置）
- **自动备份静态配置**：重置前自动把网卡的静态 IP、子网掩码、网关、DNS 写入程序同目录的 `ip_backup.json`
- **一键恢复静态 IP**：按备份把静态配置写回对应网卡（GUID 优先、网卡名其次匹配，网卡改名也能找回）
- **交互菜单**：双击运行，直接选「重置」还是「恢复」
- **校园网认证联动（可选）**：配置 `config.json` 后，重置为 DHCP 拿到有效 IP 会自动用 `pythonw` 后台启动认证脚本（如 `login.py`）完成 Portal 登录，并在窗口显示**登录状态与最近日志（展示 5 秒）**；恢复静态 IP 时自动停止该进程
- **自动提权**：exe 内嵌管理员权限清单，双击弹 UAC，无需手动右键
- **C 原生单文件**：启动约 60 毫秒（秒开），体积 62KB，不依赖 Python / 运行时，Windows 10 / 11 开箱即用

## 下载使用

到 [Releases](https://github.com/GaoCi9008/ResetNetworkDHCP/releases/latest) 页面下载最新版 `ResetNetworkDHCP.exe`，放到任意目录，双击运行即可。

- 首次运行会弹 UAC 授权窗口，点「是」（重置需要管理员权限；没点「是」或被拦截会导致 netsh 失败，联动也不会触发）
- 若浏览器下载的 exe 被 SmartScreen 拦截（"Windows 已保护你的电脑"），点「更多信息」→「仍要运行」即可；这是未签名小工具的常见提示
- 备份文件 `ip_backup.json` 会生成在 exe 同目录，请不要删除——恢复静态 IP 全靠它

### 交互菜单（双击运行）

```
==================================================
  网卡 DHCP 重置 / 静态 IP 恢复工具
==================================================

请选择操作：
  [1] 重置网卡为 DHCP（自动获取 IP / DNS，重置前自动备份当前静态配置）
  [2] 恢复备份的静态 IP 配置
  [3] 查看当前网卡及 IP 配置
  [0] 退出
```

推荐流程：

1. 到工作室，手动设好要用的静态 IP
2. 准备回寝室：插上网线（或连校园 WiFi）→ 双击 exe → 选 `1`：自动备份静态 IP、重置为 DHCP，拿到有效 IP 后自动启动校园网认证，并显示登录状态和日志（5 秒）
3. 第二天到工作室：双击 exe → 选 `2`：自动恢复那套静态 IP，同时停止校园网认证脚本

### 命令行参数

| 参数 | 说明 |
| --- | --- |
| `--reset` | 直接重置所有物理网卡为 DHCP（重置前自动备份静态配置） |
| `--restore` | 恢复备份文件中的静态 IP 配置（默认全部，可配合 `--name`） |
| `--all` | 重置时包含虚拟网卡（默认只处理物理网卡） |
| `--name "WLAN"` | 只处理指定网卡，可重复使用；先精确匹配，匹配不到才按子串匹配 |
| `--list` | 列出所有网卡及当前 IP / DNS 配置 |
| `--dry-run` | 只打印将要执行的 netsh 命令，不做任何修改 |
| `--restart` | 重置后禁用再启用网卡，使其立即生效（远程连接时慎用，会短暂断网） |
| `--no-pause` | 结束后不等待按键 |

示例：

```powershell
.\ResetNetworkDHCP.exe --list
.\ResetNetworkDHCP.exe --reset --name "以太网"
.\ResetNetworkDHCP.exe --restore --dry-run
```

## 校园网自动认证联动（可选）

如果校园网需要 Portal 登录（配套登录脚本见 [SCITC-CMCC](https://github.com/GaoCi9008/SCITC-CMCC)，四川信息职业技术学院 · 中国移动校园网自动登录脚本），在 exe 同目录放一个 `config.json`（参考仓库里的 `config.json.example`）：

```json
{
  "campus_login": {
    "enabled": true,
    "pythonw": "D:\\Python314\\pythonw.exe",
    "script": "D:\\code\\SCITC-CMCC\\开机自动认证\\login.py",
    "wait_ip_seconds": 15,
    "watch_minutes": 10
  }
}
```

| 字段 | 说明 |
| --- | --- |
| `enabled` | 是否启用联动 |
| `pythonw` | 无窗口 Python 解释器路径（只写 `pythonw` 则从 PATH 查找） |
| `script` | 自动认证脚本路径；脚本自己负责探测校园网、登录、断网重连、离开后退出 |
| `wait_ip_seconds` | 重置为 DHCP 后同步等待网卡拿到有效 IPv4（排除 169.254.x.x）的秒数 |
| `watch_minutes` | 若 `wait_ip_seconds` 内还没拿到 IP（网线没插 / WiFi 没连上），转入后台等待的最长分钟数；拿到 IP 后自动启动 `script`；填 `0` 关闭后台等待 |

联动行为：

- 菜单选 `1` / `--reset`：重置成功并拿到有效 IP 后，用 `pythonw` 后台隐藏启动 `script`，然后**显示登录状态（成功 / 失败 / 运行中）和最近 15 行日志，展示 5 秒**；无论脚本启动成功、立即退出还是已在运行都会显示（脚本启动后立即退出通常是不在校园网环境或被安全软件拦截）；若检测到同类脚本已在运行则不会重复启动
- 非管理员运行时会自动弹 UAC 提权重启自己（exe 内嵌 `requireAdministrator` 清单，程序内另有自提权兜底）
- 重置后 `wait_ip_seconds` 内网卡还没拿到 IP：自动转入后台等待模式，网卡一拿到有效 IP 就启动 `script`，最多等待 `watch_minutes` 分钟
- 菜单选 `2` / `--restore`：恢复静态 IP 成功后，自动结束之前由本工具后台启动的 `script` 进程和后台等待进程（PID 记录在 `campus_login.pid` / `campus_watch.pid`）
- `config.json` 不存在或 `enabled=false` 时不做任何联动

## 备份文件说明

备份保存在 exe 同目录的 `ip_backup.json`：

- 只有当前存在静态配置（静态 IP 或静态 DNS）的网卡才会被备份；已是 DHCP 的网卡不写入，也不会覆盖它之前的备份
- 每张网卡只保留最近一次的静态配置（按 GUID / 网卡名覆盖旧记录）
- 恢复时网卡改名了会按接口 GUID 匹配；网卡处于禁用状态时会跳过并提示

## 工作原理

网卡列表和当前 IP 配置直接读取 Windows API（`GetAdaptersAddresses`）和注册表（`Tcpip\Parameters\Interfaces\<GUID>`），不依赖 PowerShell；物理/虚拟网卡通过网卡类注册表的 `Characteristics`（NCF_PHYSICAL）判断。配置修改调用系统自带 `netsh`：

重置为 DHCP（每张网卡）：

```bat
netsh interface ipv4 set address name="<网卡>" source=dhcp
netsh interface ipv4 set dnsservers name="<网卡>" source=dhcp
netsh interface ipv6 set dnsservers name="<网卡>" source=dhcp
netsh interface ipv6 set interface name="<网卡>" routerdiscovery=enabled
```

恢复静态 IP（按备份）：

```bat
netsh interface ipv4 set address name="<网卡>" source=static address=<IP> mask=<掩码> gateway=<网关>
netsh interface ipv4 set dnsservers name="<网卡>" source=static address=<主DNS> register=primary validate=no
netsh interface ipv4 add dnsservers name="<网卡>" address=<备用DNS> index=2 validate=no
```

## 从源码构建

需要 MinGW-w64（gcc + windres），x64：

```powershell
windres manifest.rc -O coff -o manifest.o
gcc -O2 -s -static -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601 ^
    reset_dhcp.c manifest.o -o ResetNetworkDHCP.exe -liphlpapi -ladvapi32 -lshell32
```

生成的 `ResetNetworkDHCP.exe` 即为带管理员清单的单文件成品。两点注意：

- `manifest.rc` 里资源类型必须写数字 `24`（`1 24 "app.manifest"`），写 `RT_MANIFEST` 不会被 Windows 识别，不会触发 UAC
- 部分 MinGW 发行版（如 winlibs）自带 `x86_64-w64-mingw32\lib\default-manifest.o`（默认 `asInvoker` 清单），链接时会顶掉自定义清单导致不弹 UAC；构建前先把它移走或改名

## 已知限制

- 仅支持 Windows 10 / 11（x64）
- 静态 / 自动切换只针对 IPv4；IPv6 部分只做「恢复为自动获取」
- 恢复静态 IP 时只恢复主 IP（一张网卡配置多个静态 IP 的情况不保留）
- 备份文件与 exe 同目录，移动 exe 时记得带上 `ip_backup.json`

## 版本历史

- v2.0.1：修复 UAC 清单被 MinGW 默认 `asInvoker` 清单覆盖导致未提权（netsh 失败、联动不触发）；新增非管理员自提权兜底；联动后无论启动成功与否都显示登录状态与日志
- v2.0.0：改用 C 重写（此前为 Python + PyInstaller），启动秒开、体积从 9.4MB 降至 62KB；新增联动时显示登录状态与日志（5 秒）
- v1.0.1：修复重置后未拿到 IP 时联动不触发的问题，新增后台等待模式
- v1.0.0：首个版本（Python）

## License

[MIT](LICENSE)
