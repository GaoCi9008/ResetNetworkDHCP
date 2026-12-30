# -*- coding: utf-8 -*-
"""网卡 DHCP 重置 / 静态 IP 备份恢复工具

功能：
  - 重置：把网卡的 IPv4 / IPv6 配置重置为自动获取（DHCP）
  - 备份：重置前自动把选中网卡当前的静态 IP / 掩码 / 网关 / DNS 备份到
          程序同目录的 ip_backup.json
  - 恢复：把备份的静态 IP 配置写回对应网卡
  - 双击运行（不带参数）时显示交互菜单，选择“重置为 DHCP”或“恢复静态 IP”
  - 联动（可选）：在 config.json 的 campus_login 中配置校园网认证脚本 login.py 后，
          重置为 DHCP 拿到有效 IP 时自动用 pythonw 后台启动它完成校园网认证；
          等待超时仍未拿到 IP 时转入后台等待（--campus-watch 模式），
          拿到 IP 后自动启动；恢复静态 IP 时自动停止由本工具启动的这些进程

用法：
  ResetNetworkDHCP.exe                 交互菜单（重置 / 恢复 / 查看网卡）
  ResetNetworkDHCP.exe --reset         直接重置所有物理网卡为 DHCP（先自动备份静态配置）
  ResetNetworkDHCP.exe --restore       恢复备份文件中的静态 IP 配置（默认全部，可配合 --name）
  ResetNetworkDHCP.exe --all           重置所有已启用的网卡（含虚拟网卡）
  ResetNetworkDHCP.exe --name "WLAN"   只处理指定网卡（可重复使用）
  ResetNetworkDHCP.exe --list          列出所有网卡及当前 IP 配置后退出
  ResetNetworkDHCP.exe --dry-run       只打印将要执行的命令，不做任何修改
  ResetNetworkDHCP.exe --restart       重置完成后重启网卡使其立即生效
  ResetNetworkDHCP.exe --no-pause      结束后不等待按键
"""

import argparse
import ctypes
import ipaddress
import json
import os
import shutil
import subprocess
import sys
import time

APP_TITLE = "网卡 DHCP 重置 / 静态 IP 恢复工具"
BACKUP_FILENAME = "ip_backup.json"
CONFIG_FILENAME = "config.json"
CAMPUS_PID_FILENAME = "campus_login.pid"
CAMPUS_WATCH_PID_FILENAME = "campus_watch.pid"
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


# ---------------------------------------------------------------- 基础工具

def decode(data):
    """按 Windows 编码解码子进程输出（netsh 为 OEM/GBK，Windows 下 mbcs 即当前 ANSI 代码页）。"""
    for enc in ("mbcs", "utf-8"):
        try:
            return data.decode(enc)
        except (UnicodeDecodeError, LookupError):
            continue
    return data.decode("utf-8", errors="replace")


def run_hidden(cmd):
    """执行命令并捕获输出（不弹出窗口）。"""
    return subprocess.run(cmd, capture_output=True, creationflags=CREATE_NO_WINDOW)


def set_console_title():
    try:
        ctypes.windll.kernel32.SetConsoleTitleW(APP_TITLE)
    except Exception:
        pass


def ensure_utf8_stdout():
    """统一标准输出为 UTF-8，避免管道/重定向时出现编码不一致的乱码。"""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass


def app_dir():
    """程序所在目录（exe 同目录，脚本运行时为脚本目录）。"""
    if getattr(sys, "frozen", False):
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))


def backup_path():
    return os.path.join(app_dir(), BACKUP_FILENAME)


def prefix_to_mask(prefix):
    try:
        return str(ipaddress.IPv4Network("0.0.0.0/%d" % int(prefix)).netmask)
    except ValueError:
        return ""


# ---------------------------------------------------------------- 权限

def is_admin():
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def relaunch_as_admin(argv):
    """用 UAC 提权重新启动自身（直接 python 运行脚本、或 exe 未内嵌 UAC 清单时使用）。"""
    try:
        if getattr(sys, "frozen", False):
            exe = sys.executable
            params = subprocess.list2cmdline(argv)
        else:
            exe = sys.executable
            params = subprocess.list2cmdline([os.path.abspath(sys.argv[0])] + list(argv))
        rc = ctypes.windll.shell32.ShellExecuteW(None, "runas", exe, params, None, 1)
        return rc > 32
    except Exception:
        return False


# ---------------------------------------------------------------- 网卡枚举

PS_QUERY = r"""
$ErrorActionPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$result = @(Get-NetAdapter | ForEach-Object {
    $a = $_
    $idx = $a.ifIndex
    $reg = Get-ItemProperty -Path ('HKLM:\SYSTEM\CurrentControlSet\Services\Tcpip\Parameters\Interfaces\' + $a.InterfaceGuid) -ErrorAction SilentlyContinue
    $ipIf = Get-NetIPInterface -InterfaceIndex $idx -AddressFamily IPv4 -ErrorAction SilentlyContinue | Select-Object -First 1
    $addr = Get-NetIPAddress -InterfaceIndex $idx -AddressFamily IPv4 -ErrorAction SilentlyContinue | Where-Object { $_.PrefixOrigin -ne 'WellKnown' -and $_.IPAddress -ne '127.0.0.1' } | Select-Object -First 1
    $route = Get-NetRoute -InterfaceIndex $idx -AddressFamily IPv4 -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue | Sort-Object RouteMetric | Select-Object -First 1
    $nameServer = ''
    if ($reg -and $reg.NameServer) { $nameServer = [string]$reg.NameServer }
    $dnsList = @()
    if ($nameServer.Trim() -ne '') { $dnsList = @($nameServer -split '[\s,]+' | Where-Object { $_ -match '^\d{1,3}(\.\d{1,3}){3}$' }) }
    $gateway = ''
    if ($route -and $route.NextHop -and $route.NextHop -ne '0.0.0.0') { $gateway = [string]$route.NextHop }
    $ip = ''
    $prefix = 0
    if ($addr) { $ip = [string]$addr.IPAddress; $prefix = [int]$addr.PrefixLength }
    [pscustomobject]@{
        name = [string]$a.Name
        desc = [string]$a.InterfaceDescription
        status = [string]$a.Status
        virtual = [bool]$a.Virtual
        hardware = [bool]$a.HardwareInterface
        guid = [string]$a.InterfaceGuid
        ipDhcp = (($null -eq $ipIf) -or ([string]$ipIf.Dhcp -eq 'Enabled'))
        ip = $ip
        prefix = $prefix
        gateway = $gateway
        dnsDhcp = ($dnsList.Count -eq 0)
        dns = @($dnsList)
    }
})
$result | ConvertTo-Json -Compress
"""


def get_adapters_powershell():
    """通过 PowerShell 获取网卡列表及 IPv4 配置，返回 None 表示不可用。"""
    try:
        r = run_hidden(["powershell", "-NoProfile", "-NonInteractive", "-Command", PS_QUERY])
    except OSError:
        return None
    if r.returncode != 0 or not r.stdout.strip():
        return None
    try:
        data = json.loads(r.stdout.decode("utf-8", errors="replace"))
    except json.JSONDecodeError:
        return None
    if isinstance(data, dict):
        data = [data]
    adapters = []
    for item in data:
        if not isinstance(item, dict) or not item.get("name"):
            continue
        dns = item.get("dns") or []
        if isinstance(dns, str):
            dns = [dns]
        dns = [str(x).strip() for x in dns if str(x).strip()]
        cfg = {
            "guid": str(item.get("guid") or ""),
            "ip_dhcp": bool(item.get("ipDhcp", True)),
            "ip": str(item.get("ip") or ""),
            "prefix": int(item.get("prefix") or 0),
            "gateway": str(item.get("gateway") or ""),
            "dns_dhcp": bool(item.get("dnsDhcp", True)),
            "dns": dns,
        }
        cfg["mask"] = prefix_to_mask(cfg["prefix"]) if cfg["ip"] and cfg["prefix"] else ""
        adapters.append({
            "name": str(item.get("name")),
            "desc": str(item.get("desc") or ""),
            "status": str(item.get("status") or ""),
            "virtual": bool(item.get("virtual", False)),
            "hardware": bool(item.get("hardware", False)),
            "cfg": cfg,
        })
    return adapters


def get_adapters_netsh():
    """PowerShell 不可用时的兜底：解析 netsh interface show interface 的输出（无 IP 配置信息）。"""
    try:
        r = run_hidden(["netsh", "interface", "show", "interface"])
    except OSError:
        return None
    if r.returncode != 0:
        return None
    adapters = []
    for line in decode(r.stdout).splitlines():
        if "---" in line:
            continue
        parts = line.split(None, 3)
        if len(parts) < 4:
            continue
        name = parts[3].strip()
        if not name or name in ("接口名称", "Interface Name"):
            continue
        adapters.append({
            "name": name,
            "desc": "",
            "status": "",
            "virtual": False,
            "hardware": False,
            "cfg": None,
        })
    return adapters


def get_adapters():
    adapters = get_adapters_powershell()
    if adapters is None:
        adapters = get_adapters_netsh()
    return adapters or []


def is_usable(adapter):
    return adapter["status"] not in ("Disabled", "Not Present")


def select_adapters(adapters, wanted_names, use_all):
    if wanted_names:
        selected = []
        for wanted in wanted_names:
            key = wanted.lower()
            matched = [a for a in adapters if a["name"].lower() == key]
            if not matched:
                matched = [a for a in adapters
                           if key in a["name"].lower() or key in a["desc"].lower()]
            if not matched:
                print(f"  [警告] 未找到匹配的网卡：{wanted}")
            for a in matched:
                if a not in selected:
                    selected.append(a)
        return selected
    usable = [a for a in adapters if is_usable(a)]
    if use_all:
        return usable
    physical = [a for a in usable if a["hardware"]]
    return physical or usable


# ---------------------------------------------------------------- 配置描述

def describe_cfg(adapter):
    """描述网卡当前 IP 配置（用于列表和备份提示）。"""
    cfg = adapter.get("cfg")
    if not cfg:
        return ""
    if cfg["ip_dhcp"]:
        if cfg["ip"]:
            ip_txt = f"自动获取（当前 {cfg['ip']}/{cfg['prefix']}）"
        else:
            ip_txt = "自动获取（当前无地址）"
    else:
        if cfg["ip"]:
            ip_txt = f"静态 {cfg['ip']}/{cfg['prefix']}"
            if cfg["gateway"]:
                ip_txt += f"，网关 {cfg['gateway']}"
        else:
            ip_txt = "未配置地址（DHCP 已关闭）"
    if cfg["dns_dhcp"] or not cfg["dns"]:
        dns_txt = "自动获取"
    else:
        dns_txt = "静态 " + ", ".join(cfg["dns"])
    return f"IPv4：{ip_txt}    DNS：{dns_txt}"


def describe_backup(entry):
    """描述一条备份记录。"""
    if entry.get("ip_dhcp"):
        ip_txt = "IP：自动获取"
    else:
        ip_txt = f"IP：静态 {entry.get('ip') or '?'}/{entry.get('prefix') or '?'}"
        if entry.get("gateway"):
            ip_txt += f"，网关 {entry['gateway']}"
    dns = [str(d).strip() for d in (entry.get("dns") or []) if str(d).strip()]
    if entry.get("dns_dhcp") or not dns:
        dns_txt = "DNS：自动获取"
    else:
        dns_txt = "DNS：" + ", ".join(dns)
    return f"{ip_txt}；{dns_txt}"


def has_static_config(adapter):
    """是否有需要备份的静态配置（静态 IP 地址或静态 DNS）。"""
    cfg = adapter.get("cfg")
    if not cfg:
        return False
    return ((not cfg["ip_dhcp"]) and bool(cfg["ip"])) or ((not cfg["dns_dhcp"]) and bool(cfg["dns"]))


# ---------------------------------------------------------------- 备份存储

def load_backup():
    path = backup_path()
    if not os.path.isfile(path):
        return {"adapters": []}
    try:
        with open(path, "r", encoding="utf-8-sig") as f:
            data = json.load(f)
    except (OSError, ValueError):
        print(f"[警告] 备份文件无法解析：{path}")
        return {"adapters": []}
    if not isinstance(data, dict):
        return {"adapters": []}
    if not isinstance(data.get("adapters"), list):
        data["adapters"] = []
    return data


def save_backup(data):
    try:
        with open(backup_path(), "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False, indent=2)
        return True
    except OSError:
        return False


def make_backup_entry(adapter):
    cfg = adapter["cfg"]
    ip = str(cfg.get("ip") or "").strip()
    dns = [str(d).strip() for d in (cfg.get("dns") or []) if str(d).strip()]
    return {
        "name": adapter["name"],
        "desc": adapter["desc"],
        "guid": cfg.get("guid", ""),
        "saved_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        # 没有实际地址可恢复时按自动获取记录，保证备份始终可恢复
        "ip_dhcp": bool(cfg["ip_dhcp"]) or not ip,
        "ip": ip,
        "prefix": cfg.get("prefix", 0),
        "mask": cfg.get("mask", ""),
        "gateway": cfg.get("gateway", ""),
        "dns_dhcp": bool(cfg["dns_dhcp"]) or not dns,
        "dns": dns,
    }


def update_backup(adapters_to_save):
    """把网卡的静态配置写入备份文件（按 GUID / 网卡名覆盖旧记录），返回 (是否成功, 保存的记录)。"""
    data = load_backup()
    entries = data.get("adapters")
    if not isinstance(entries, list):
        entries = []
    saved = []
    for a in adapters_to_save:
        entry = make_backup_entry(a)
        saved.append(entry)
        guid = (entry.get("guid") or "").lower()
        name = entry["name"].lower()
        for i, e in enumerate(entries):
            eg = str(e.get("guid") or "").lower()
            en = str(e.get("name") or "").lower()
            if (guid and eg == guid) or en == name:
                entries[i] = entry
                break
        else:
            entries.append(entry)
    data["adapters"] = entries
    data["saved_at"] = time.strftime("%Y-%m-%d %H:%M:%S")
    return save_backup(data), saved


def find_adapter_for_entry(adapters, entry):
    """按 GUID 优先、网卡名其次，在现有网卡中查找备份对应的网卡。"""
    guid = str(entry.get("guid") or "").lower()
    name = str(entry.get("name") or "").lower()
    if guid:
        for a in adapters:
            cfg = a.get("cfg") or {}
            if str(cfg.get("guid") or "").lower() == guid:
                return a
    for a in adapters:
        if a["name"].lower() == name:
            return a
    return None


# ---------------------------------------------------------------- 重置 / 恢复命令

def execute_steps(steps, dry_run):
    """依次执行 netsh 步骤。steps: [(描述, 命令参数列表, 是否必需)]。"""
    ok = True
    for label, cmd, required in steps:
        if dry_run:
            print(f"    [dry-run] {subprocess.list2cmdline(cmd)}")
            continue
        r = run_hidden(cmd)
        if r.returncode == 0:
            print(f"    [成功] {label}")
        else:
            detail = (decode(r.stdout) + "\n" + decode(r.stderr)).strip()
            detail = " ".join(detail.split())
            if required:
                print(f"    [失败] {label}  {detail}")
                ok = False
            else:
                print(f"    [跳过] {label}（可选步骤未生效）")
    return ok


def configure_adapter(adapter, dry_run):
    """把网卡重置为 DHCP。"""
    name = adapter["name"]
    steps = [
        ("IPv4 地址设为自动获取 (DHCP)",
         ["netsh", "interface", "ipv4", "set", "address", f"name={name}", "source=dhcp"], True),
        ("IPv4 DNS 设为自动获取",
         ["netsh", "interface", "ipv4", "set", "dnsservers", f"name={name}", "source=dhcp"], True),
        ("IPv6 DNS 设为自动获取",
         ["netsh", "interface", "ipv6", "set", "dnsservers", f"name={name}", "source=dhcp"], False),
        ("IPv6 启用自动配置（路由器发现）",
         ["netsh", "interface", "ipv6", "set", "interface", f"name={name}", "routerdiscovery=enabled"], False),
    ]
    return execute_steps(steps, dry_run)


def build_restore_steps(entry, name):
    """根据备份记录生成恢复静态 IP 的 netsh 步骤；备份数据不完整时返回 None。"""
    steps = []
    if entry.get("ip_dhcp"):
        steps.append(("IPv4 恢复为自动获取",
                      ["netsh", "interface", "ipv4", "set", "address", f"name={name}", "source=dhcp"], True))
    else:
        ip = str(entry.get("ip") or "").strip()
        mask = str(entry.get("mask") or "").strip()
        if not mask and entry.get("prefix"):
            mask = prefix_to_mask(entry["prefix"])
        if not ip or not mask:
            return None
        gateway = str(entry.get("gateway") or "").strip()
        cmd = ["netsh", "interface", "ipv4", "set", "address", f"name={name}", "source=static",
               f"address={ip}", f"mask={mask}"]
        cmd.append(f"gateway={gateway}" if gateway else "gateway=none")
        steps.append((f"恢复静态 IP：{ip}/{entry.get('prefix') or mask}，网关 {gateway or '无'}", cmd, True))

    dns = [str(d).strip() for d in (entry.get("dns") or []) if str(d).strip()]
    if entry.get("dns_dhcp") or not dns:
        steps.append(("DNS 恢复为自动获取",
                      ["netsh", "interface", "ipv4", "set", "dnsservers", f"name={name}", "source=dhcp"], True))
    else:
        steps.append((f"恢复静态 DNS：{', '.join(dns)}",
                      ["netsh", "interface", "ipv4", "set", "dnsservers", f"name={name}",
                       "source=static", f"address={dns[0]}", "register=primary", "validate=no"], True))
        for i, d in enumerate(dns[1:], start=2):
            steps.append((f"添加备用 DNS：{d}",
                          ["netsh", "interface", "ipv4", "add", "dnsservers", f"name={name}",
                           f"address={d}", f"index={i}", "validate=no"], False))
    return steps


def restore_adapter(entry, adapter_name, dry_run):
    steps = build_restore_steps(entry, adapter_name)
    if steps is None:
        print("    [失败] 备份数据不完整（缺少 IP 或子网掩码），无法恢复")
        return False
    return execute_steps(steps, dry_run)


def restart_adapter(name):
    """禁用再启用网卡，使 DHCP 立即重新获取地址。"""
    r1 = run_hidden(["netsh", "interface", "set", "interface", f"name={name}", "admin=disabled"])
    time.sleep(1.5)
    r2 = run_hidden(["netsh", "interface", "set", "interface", f"name={name}", "admin=enabled"])
    return r1.returncode == 0 and r2.returncode == 0


def current_ipv4(name):
    """返回网卡当前的 IPv4 地址列表；无法查询时返回 None。"""
    escaped = name.replace("'", "''")
    ps = (
        "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;"
        f"Get-NetIPAddress -InterfaceAlias '{escaped}' -AddressFamily IPv4 "
        "-ErrorAction SilentlyContinue | Select-Object -ExpandProperty IPAddress | ConvertTo-Json -Compress"
    )
    try:
        r = run_hidden(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps])
    except OSError:
        return None
    if r.returncode != 0:
        return None
    text = r.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        return []
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return None
    if isinstance(data, str):
        data = [data]
    return [x for x in data if isinstance(x, str)]


def show_ip_summary(names, wait=0):
    if wait:
        time.sleep(wait)
    print("\n当前 IPv4 地址：")
    for name in names:
        ips = current_ipv4(name)
        if ips is None:
            continue
        if not ips:
            print(f"  {name}：暂未获取到地址（请稍候几秒再看）")
        elif all(ip.startswith("169.254.") for ip in ips):
            print(f"  {name}：{', '.join(ips)}（169.254 为临时地址，未获取到有效 IP）")
        else:
            print(f"  {name}：{', '.join(ips)}")


# ---------------------------------------------------------------- 校园网自动认证联动

def config_path():
    return os.path.join(app_dir(), CONFIG_FILENAME)


def pid_path():
    return os.path.join(app_dir(), CAMPUS_PID_FILENAME)


def watch_pid_path():
    return os.path.join(app_dir(), CAMPUS_WATCH_PID_FILENAME)


def load_config():
    """读取 exe 同目录的 config.json；不存在或解析失败时返回默认配置。"""
    camp = {"enabled": False, "pythonw": "pythonw", "script": "",
            "wait_ip_seconds": 15, "watch_minutes": 10}
    path = config_path()
    if not os.path.isfile(path):
        return {"campus_login": camp}
    try:
        with open(path, "r", encoding="utf-8-sig") as f:
            data = json.load(f)
    except (OSError, ValueError):
        print(f"[警告] 配置文件无法解析，已忽略：{path}")
        return {"campus_login": camp}
    if isinstance(data, dict) and isinstance(data.get("campus_login"), dict):
        camp.update(data["campus_login"])
    return {"campus_login": camp}


def campus_login_enabled(camp):
    enabled = camp.get("enabled")
    if isinstance(enabled, str):
        enabled = enabled.strip().lower() in ("1", "true", "yes", "on")
    return bool(enabled) and bool(str(camp.get("script") or "").strip())


def get_wait_seconds(camp):
    try:
        return max(0, int(camp.get("wait_ip_seconds", 15)))
    except (TypeError, ValueError):
        return 15


def get_watch_seconds(camp):
    """后台等待模式下最长等待的秒数（watch_minutes 分钟，0 表示不启用后台等待）。"""
    try:
        return max(0, int(float(camp.get("watch_minutes", 10)) * 60))
    except (TypeError, ValueError):
        return 600


def query_ipv4_map():
    """一次性查询所有网卡的 IPv4 地址，返回 {网卡名: [IP...]}；失败返回 None。"""
    ps = (
        "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;"
        "Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue | "
        "Select-Object InterfaceAlias,IPAddress | ConvertTo-Json -Compress"
    )
    try:
        r = run_hidden(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps])
    except OSError:
        return None
    if r.returncode != 0:
        return None
    text = r.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        return {}
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return None
    if isinstance(data, dict):
        data = [data]
    result = {}
    for item in data:
        if isinstance(item, dict):
            alias = str(item.get("InterfaceAlias") or "")
            ip = str(item.get("IPAddress") or "")
            if alias and ip:
                result.setdefault(alias, []).append(ip)
    return result


def has_valid_ipv4(ips):
    return any(ip and ip != "0.0.0.0" and not ip.startswith("169.254.") for ip in ips)


def wait_for_valid_ipv4(names, timeout):
    """等待任一网卡拿到有效 IPv4（排除 169.254 临时地址），返回是否拿到。"""
    deadline = time.time() + max(0, timeout)
    lowered = {n.lower() for n in names}
    while True:
        mapping = query_ipv4_map()
        if mapping:
            for alias, ips in mapping.items():
                if alias.lower() in lowered and has_valid_ipv4(ips):
                    return True
        if time.time() >= deadline:
            return False
        time.sleep(1)


def find_login_processes():
    """查找正在运行的 login.py 进程（python / pythonw 启动的），返回 [{pid, cmdline}]。"""
    ps = (
        "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;"
        "$p = @(Get-CimInstance Win32_Process | Where-Object { $_.Name -match '^pythonw?\\.exe$' "
        "-and $_.CommandLine -match 'login\\.py' });"
        "if ($p.Count -gt 0) { $p | Select-Object ProcessId,CommandLine | ConvertTo-Json -Compress }"
    )
    try:
        r = run_hidden(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps])
    except OSError:
        return []
    if r.returncode != 0:
        return []
    text = r.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        return []
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return []
    if isinstance(data, dict):
        data = [data]
    result = []
    for item in data:
        if isinstance(item, dict) and item.get("ProcessId"):
            result.append({"pid": int(item["ProcessId"]), "cmdline": str(item.get("CommandLine") or "")})
    return result


def start_campus_login(camp):
    """后台用 pythonw 启动 login.py 完成校园网认证，并记录 PID 以便恢复静态 IP 时停止。"""
    script = str(camp.get("script") or "").strip()
    if not script or not os.path.isfile(script):
        print(f"\n[警告] config.json 中的校园网认证脚本不存在：{script or '(未配置)'}，跳过启动。")
        return False
    pythonw = str(camp.get("pythonw") or "pythonw").strip() or "pythonw"
    resolved = pythonw if os.path.isfile(pythonw) else shutil.which(pythonw)
    if not resolved:
        print(f"\n[警告] 找不到 pythonw：{pythonw}，请检查 config.json 中的 pythonw 路径。")
        return False
    existing = find_login_processes()
    if existing:
        print(f"\n校园网自动认证（login.py）已在运行（PID {existing[0]['pid']}），无需重复启动。")
        return True
    try:
        proc = subprocess.Popen(
            [resolved, script],
            cwd=os.path.dirname(os.path.abspath(script)),
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=CREATE_NO_WINDOW | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0),
            close_fds=True,
        )
    except OSError as e:
        print(f"\n[警告] 启动校园网自动认证失败：{e}")
        return False
    try:
        with open(pid_path(), "w", encoding="utf-8") as f:
            f.write(str(proc.pid))
    except OSError:
        pass
    time.sleep(2)
    if proc.poll() is not None:
        # 启动后立即退出：通常是不在校园网环境（认证服务器不可达）
        try:
            os.remove(pid_path())
        except OSError:
            pass
        print(f"\n校园网自动认证脚本已启动（PID {proc.pid}）但随即退出，当前可能不在校园网环境。")
        print("  可查看日志：" + os.path.join(os.path.dirname(os.path.abspath(script)), "campus_login.log"))
        return False
    print(f"\n已后台启动校园网自动认证（pythonw，PID {proc.pid}）：")
    print(f"  {resolved} {script}")
    print("  login.py 会自动检测校园网并登录、掉线重连，离开校园网后自行退出；"
          "恢复静态 IP 时本工具也会自动停止它。")
    return True


def stop_campus_login():
    """停止由本工具后台启动的 login.py（PID 记录在 campus_login.pid）；无记录时静默跳过。"""
    path = pid_path()
    if not os.path.isfile(path):
        return
    try:
        with open(path, "r", encoding="utf-8") as f:
            pid = int(f.read().strip())
    except (OSError, ValueError):
        pid = None
    try:
        os.remove(path)
    except OSError:
        pass
    if not pid:
        print("\n校园网认证 PID 记录无效，已清理记录。")
        return
    if not any(p["pid"] == pid for p in find_login_processes()):
        print("\n由本工具启动的校园网认证进程已不在运行，已清理记录。")
        return
    r = run_hidden(["taskkill", "/PID", str(pid), "/F"])
    if r.returncode == 0:
        print(f"\n已停止由本工具启动的校园网认证进程（PID {pid}）。")
    else:
        detail = " ".join((decode(r.stdout) + "\n" + decode(r.stderr)).split())
        print(f"\n[警告] 停止校园网认证进程失败（PID {pid}）：{detail}")


def find_campus_watchers():
    """查找正在运行的后台等待进程（--campus-watch 模式），返回 [{pid, cmdline}]。"""
    ps = (
        "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;"
        "$p = @(Get-CimInstance Win32_Process | Where-Object { $_.CommandLine -match '--campus-watch' "
        "-and $_.Name -match '^(ResetNetworkDHCP(\\.exe)?|pythonw?\\.exe)$' });"
        "if ($p.Count -gt 0) { $p | Select-Object ProcessId,CommandLine | ConvertTo-Json -Compress }"
    )
    try:
        r = run_hidden(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps])
    except OSError:
        return []
    if r.returncode != 0:
        return []
    text = r.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        return []
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return []
    if isinstance(data, dict):
        data = [data]
    result = []
    for item in data:
        if isinstance(item, dict) and item.get("ProcessId"):
            result.append({"pid": int(item["ProcessId"]), "cmdline": str(item.get("CommandLine") or "")})
    return result


def spawn_campus_watcher(seconds, quiet=False):
    """后台隐藏启动自身的 --campus-watch 模式：等物理网卡拿到有效 IP 后自动启动 login.py。"""
    stop_campus_watcher(quiet=True)
    try:
        if getattr(sys, "frozen", False):
            cmd = [sys.executable, "--campus-watch", str(int(seconds))]
        else:
            cmd = [sys.executable, os.path.abspath(sys.argv[0]), "--campus-watch", str(int(seconds))]
        flags = (getattr(subprocess, "DETACHED_PROCESS", 0)
                 | getattr(subprocess, "CREATE_NO_WINDOW", 0)
                 | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0))
        proc = subprocess.Popen(
            cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=flags, close_fds=True,
        )
    except OSError as e:
        if not quiet:
            print(f"[警告] 启动后台等待进程失败：{e}")
        return False
    try:
        with open(watch_pid_path(), "w", encoding="utf-8") as f:
            f.write(str(proc.pid))
    except OSError:
        pass
    if not quiet:
        minutes = max(1, int(seconds // 60))
        print(f"已转入后台等待（PID {proc.pid}，最多 {minutes} 分钟）：网卡拿到有效 IP 后会"
              "自动启动校园网认证，无需再次操作。")
    return True


def stop_campus_watcher(quiet=False):
    """停止由本工具启动的后台等待进程；无进程时静默跳过。"""
    path = watch_pid_path()
    if os.path.isfile(path):
        try:
            os.remove(path)
        except OSError:
            pass
    watchers = find_campus_watchers()
    if not watchers:
        return
    for p in watchers:
        run_hidden(["taskkill", "/PID", str(p["pid"]), "/T", "/F"])
    if not quiet:
        if find_campus_watchers():
            print("[警告] 后台等待进程未能全部停止，请手动结束 ResetNetworkDHCP.exe。")
        else:
            print("已停止后台等待进程。")


def watch_campus_login(seconds):
    """内部模式（--campus-watch）：轮询等待物理网卡拿到有效 IPv4 后启动 login.py。"""
    deadline = time.time() + max(1, int(seconds))
    while time.time() < deadline:
        camp = load_config()["campus_login"]
        if not campus_login_enabled(camp):
            return 1
        for a in get_adapters():
            if not a.get("hardware") or not is_usable(a):
                continue
            cfg = a.get("cfg") or {}
            if has_valid_ipv4([str(cfg.get("ip") or "")]):
                start_campus_login(camp)
                return 0
        time.sleep(2)
    return 1


# ---------------------------------------------------------------- 业务操作

def backup_static_configs(selected, dry_run):
    """重置前把选中网卡的静态配置备份到 ip_backup.json。"""
    to_backup = [a for a in selected if has_static_config(a)]
    if not to_backup:
        print("\n所选网卡当前均为自动获取（DHCP），无需备份静态配置。")
        return
    print("\n检测到以下网卡正在使用静态配置，重置前自动备份：")
    for a in to_backup:
        print(f"  - {a['name']}：{describe_cfg(a)}")
    if dry_run:
        print(f"  [dry-run] 将写入备份文件：{backup_path()}")
        return
    ok, _ = update_backup(to_backup)
    if ok:
        print(f"  已写入备份文件：{backup_path()}")
    else:
        print("  [警告] 备份文件写入失败，仍将继续重置。")


def do_reset(adapters, args):
    selected = select_adapters(adapters, args.name, args.all)
    if not selected:
        print("没有可处理的网卡。可用 --list 查看网卡列表，或用 --name 指定网卡。")
        return 1

    print(f"\n将重置以下 {len(selected)} 个网卡为 DHCP（自动获取）：")
    for a in selected:
        print(f"  - {a['name']}")

    backup_static_configs(selected, args.dry_run)

    success = 0
    failed = 0
    for i, a in enumerate(selected, 1):
        print(f"\n[{i}/{len(selected)}] 处理网卡：{a['name']}")
        if configure_adapter(a, args.dry_run):
            success += 1
        else:
            failed += 1

        if args.restart and not args.dry_run:
            if is_usable(a):
                print("    正在重启网卡 ...")
                if restart_adapter(a["name"]):
                    print("    [成功] 网卡已重启")
                else:
                    print("    [警告] 网卡重启失败，请手动禁用再启用该网卡")
            else:
                print("    [跳过] 网卡处于禁用状态，未重启")

    camp = load_config()["campus_login"]
    camp_on = campus_login_enabled(camp)

    if args.dry_run:
        print("\n[dry-run] 以上为将要执行的命令，未做任何修改。")
        if camp_on:
            print("[dry-run] 重置成功并获取到 IP 后，将后台启动校园网认证："
                  f"{camp.get('pythonw')} {camp.get('script')}")
            if get_watch_seconds(camp) > 0:
                print(f"[dry-run] 若 {get_wait_seconds(camp)} 秒内未拿到 IP，将转入后台等待"
                      f"（最多 {max(1, get_watch_seconds(camp) // 60)} 分钟）拿到 IP 后再启动")
    else:
        print(f"\n完成：成功 {success} 个，失败 {failed} 个。")
        names = [a["name"] for a in selected]
        if success > 0 and camp_on:
            wait_seconds = get_wait_seconds(camp)
            print(f"\n等待网卡获取 IPv4 地址（最多 {wait_seconds} 秒）...")
            got_ip = wait_for_valid_ipv4(names, wait_seconds)
            show_ip_summary(names)
            if got_ip:
                start_campus_login(camp)
            else:
                watch_seconds = get_watch_seconds(camp)
                if watch_seconds > 0:
                    print("\n暂未获取到有效 IPv4 地址（网卡可能还没连上网），转入后台等待 ...")
                    spawn_campus_watcher(watch_seconds)
                else:
                    print("\n未获取到有效 IPv4 地址，跳过启动校园网自动认证。"
                          "请连上网络（插网线 / 连校园网 WiFi）后重新运行本工具或手动运行 login.py。")
        else:
            show_ip_summary(names, wait=2)

    return 0 if failed == 0 else 1


def choose_backup_entries(entries):
    """交互式选择要恢复的备份记录。"""
    print("\n备份记录如下：")
    for i, e in enumerate(entries, 1):
        when = e.get("saved_at") or "未知时间"
        print(f"  [{i}] {e.get('name')}    {describe_backup(e)}    备份时间：{when}")
    print("提示：输入编号（多个用空格或逗号分隔）；直接回车 = 恢复全部；输入 0 = 取消。")
    while True:
        try:
            text = input("请选择要恢复的备份：").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            return []
        if text == "":
            return list(entries)
        if text == "0":
            return []
        chosen = []
        bad = False
        for token in text.replace(",", " ").replace("，", " ").split():
            if not token.isdigit():
                bad = True
                break
            idx = int(token)
            if idx < 1 or idx > len(entries):
                bad = True
                break
            if entries[idx - 1] not in chosen:
                chosen.append(entries[idx - 1])
        if bad or not chosen:
            print("输入无效，请输入 1 ~ %d 之间的编号。" % len(entries))
            continue
        return chosen


def do_restore(adapters, args, interactive=False):
    data = load_backup()
    entries = data.get("adapters") or []
    if not entries:
        print(f"\n没有可恢复的备份记录（备份文件：{backup_path()}）。")
        print("请先执行一次“重置为 DHCP”，程序会自动备份重置前的静态 IP 配置。")
        return 1

    if args.name:
        chosen = []
        for wanted in args.name:
            key = wanted.lower()
            matched = [e for e in entries if str(e.get("name", "")).lower() == key]
            if not matched:
                matched = [e for e in entries
                           if key in str(e.get("name", "")).lower() or key in str(e.get("desc", "")).lower()]
            if not matched:
                print(f"  [警告] 备份中没有匹配的网卡：{wanted}")
            for e in matched:
                if e not in chosen:
                    chosen.append(e)
    elif interactive:
        chosen = choose_backup_entries(entries)
    else:
        chosen = list(entries)

    if not chosen:
        print("已取消或没有可恢复的备份记录。")
        return 1

    saved_at = data.get("saved_at") or ""
    print("\n将恢复以下备份配置" + (f"（备份时间：{saved_at}）" if saved_at else "") + "：")
    for e in chosen:
        print(f"  - {e.get('name')}：{describe_backup(e)}")

    success = 0
    failed = 0
    restored_names = []
    for i, e in enumerate(chosen, 1):
        adapter = find_adapter_for_entry(adapters, e)
        print(f"\n[{i}/{len(chosen)}] 恢复网卡：{e.get('name')}")
        if adapter is None:
            print(f"    [失败] 当前系统中找不到网卡：{e.get('name')}")
            failed += 1
            continue
        if not is_usable(adapter):
            print(f"    [跳过] 网卡处于禁用状态（{adapter['status']}），请先启用后再恢复")
            failed += 1
            continue
        if restore_adapter(e, adapter["name"], args.dry_run):
            success += 1
            restored_names.append(adapter["name"])
        else:
            failed += 1

    if args.dry_run:
        print("\n[dry-run] 以上为将要执行的命令，未做任何修改。")
        if os.path.isfile(pid_path()):
            print("[dry-run] 恢复成功后将停止由本工具后台启动的校园网认证进程")
        if os.path.isfile(watch_pid_path()):
            print("[dry-run] 恢复成功后将停止后台等待进程")
    else:
        print(f"\n完成：成功 {success} 个，失败 {failed} 个。")
        if restored_names:
            show_ip_summary(restored_names, wait=1)
        if success > 0:
            stop_campus_login()
            stop_campus_watcher()
    return 0 if failed == 0 else 1


# ---------------------------------------------------------------- 交互菜单

def print_adapter_list(adapters):
    print("当前网卡列表：")
    for i, a in enumerate(adapters, 1):
        if a["hardware"]:
            kind = "物理网卡"
        elif a["virtual"]:
            kind = "虚拟网卡"
        else:
            kind = "网卡"
        status = a["status"] or "未知"
        print(f"  [{i}] {a['name']}  ({kind}，状态：{status})")
        if a["desc"]:
            print(f"      描述：{a['desc']}")
        cfg_text = describe_cfg(a)
        if cfg_text:
            print("      " + cfg_text)


def interactive_menu(adapters, args):
    while True:
        print("\n请选择操作：")
        print("  [1] 重置网卡为 DHCP（自动获取 IP / DNS，重置前自动备份当前静态配置）")
        print("  [2] 恢复备份的静态 IP 配置")
        print("  [3] 查看当前网卡及 IP 配置")
        print("  [0] 退出")
        try:
            choice = input("\n请输入编号并回车：").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            return 0
        if choice == "0":
            return 0
        if choice == "1":
            do_reset(adapters, args)
        elif choice == "2":
            do_restore(adapters, args, interactive=True)
        elif choice == "3":
            print_adapter_list(adapters)
        elif choice == "":
            continue
        else:
            print("输入无效，请输入 0 ~ 3 的数字。")


# ---------------------------------------------------------------- 入口

def build_parser():
    parser = argparse.ArgumentParser(
        prog="ResetNetworkDHCP",
        description="将网卡重置为 DHCP（自动获取 IP 和 DNS），或恢复备份的静态 IP 配置。"
                    "不带参数运行时显示交互菜单。",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--reset", action="store_true",
                      help="直接重置网卡为 DHCP（重置前自动备份静态 IP）")
    mode.add_argument("--restore", action="store_true",
                      help="恢复备份文件中的静态 IP 配置（默认全部，可配合 --name 指定）")
    parser.add_argument("--list", action="store_true", help="列出所有网卡及当前 IP 配置后退出")
    parser.add_argument("--all", action="store_true", help="重置时处理所有已启用的网卡（含虚拟网卡）")
    parser.add_argument("--name", action="append", default=[], metavar="网卡名",
                        help="只处理指定网卡，可重复使用（如 --name WLAN）")
    parser.add_argument("--dry-run", action="store_true", help="只打印将要执行的命令，不做任何修改")
    parser.add_argument("--restart", action="store_true",
                        help="重置完成后重启网卡使其立即生效（远程连接时慎用，会短暂断网）")
    parser.add_argument("--no-pause", action="store_true", help="结束后不等待按键")
    parser.add_argument("--campus-watch", type=int, default=None, metavar="秒", help=argparse.SUPPRESS)
    return parser


def finish(args, raw_argv):
    if args.no_pause or raw_argv:
        return
    try:
        input("\n按回车键退出 ...")
    except (EOFError, KeyboardInterrupt):
        pass


def main(argv=None):
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    args = build_parser().parse_args(raw_argv)
    if args.campus_watch is not None:
        ensure_utf8_stdout()
        return watch_campus_login(args.campus_watch)
    set_console_title()
    ensure_utf8_stdout()
    print("=" * 50)
    print("  " + APP_TITLE)
    print("=" * 50)

    adapters = get_adapters()
    if not adapters:
        print("未检测到任何网卡，请确认系统环境后重试。")
        finish(args, raw_argv)
        return 1

    if args.list:
        print_adapter_list(adapters)
        return 0

    if not args.dry_run and not is_admin():
        print("需要管理员权限，正在请求提权（请在弹出的窗口中点击“是”）...")
        if relaunch_as_admin(raw_argv):
            return 0
        print("提权失败或已取消，请右键本程序选择“以管理员身份运行”。")
        finish(args, raw_argv)
        return 1

    if not raw_argv:
        return interactive_menu(adapters, args)

    if args.restore:
        code = do_restore(adapters, args)
    else:
        code = do_reset(adapters, args)
    finish(args, raw_argv)
    return code


if __name__ == "__main__":
    sys.exit(main())
