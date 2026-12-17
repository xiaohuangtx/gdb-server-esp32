#!/usr/bin/env python3
"""Print the firmware section of the release notes (Markdown) for the files in <dist>.

File names come from tools/ci/package.sh:
  gdb-server-esp32-<version>-<target>-<full|ota>-<size>[-quad|-octal].bin
Whether a firmware has the flm partition and OTA partitions is read from
partitions/<size>.csv. The Keil driver (GdbEsp32-keil.zip), the skill
(mcu-debug-skill.zip) and the VS Code extension (gdb-esp32.vsix) in <dist>
are listed in a table of tools. With --download-url the file names link to
<url>/<file name>, e.g. the release assets
https://github.com/<owner>/<repo>/releases/download/<tag>.
"""

import argparse
import re
import sys
from pathlib import Path

NAME_RE = re.compile(r"^gdb-server-esp32-(?P<ver>.+)-(?P<target>esp32[a-z0-9]*)-(?P<kind>full|ota)"
                     r"-(?P<size>\d+m)(?:-(?P<psram>quad|octal))?\.bin$")

# Tools in the notes when they are in <dist>: file name -> (name, description)
TOOLS = {
    # Keil µVision driver from tools/keil/build.sh
    "GdbEsp32-keil.zip": ("Keil 调试驱动",
                          "Keil µVision 的调试驱动，直接连调试器的 GDB server 调试和下载，不需要 elaphureLink。"
                          "解压后双击 `install.bat` 安装，用法见压缩包里的 README.md"),
    # mcu-debug skill from tools/skill/package.sh
    "mcu-debug-skill.zip": ("MCU 调试 skill",
                            "给 AI Agent（Claude Code、Codex CLI 等）用的调试 skill，只需要 Python 3。"
                            "解压到 `~/.claude/skills/` 或 `~/.codex/skills/`（得到 `mcu-debug` 目录），"
                            "重启 CLI 生效，用法见压缩包里的 README.md"),
    # VS Code extension from tools/vscode (npm run package)
    "gdb-esp32.vsix": ("VS Code 插件",
                       "在 VS Code 里扫描调试器、用 Cortex-Debug 调试、烧录、看 RTT 和串口、分析 HardFault。"
                       "`code --install-extension gdb-esp32.vsix` 安装，用法见仓库的 tools/vscode/README.md"),
}

TARGETS = {
    "esp32s3": "ESP32-S3",
    "esp32s31": "ESP32-S31（预览）",
    "esp32s2": "ESP32-S2",
    "esp32": "ESP32",
    "esp32c3": "ESP32-C3",
    "esp32c5": "ESP32-C5",
    "esp32c6": "ESP32-C6",
    "esp32c61": "ESP32-C61",
}

PSRAM = {
    ("esp32", None): "四线，自动识别 2 / 8MB",
    ("esp32s2", None): "四线，自动识别 2MB",
    ("esp32s3", "quad"): "四线（R2 型号）",
    ("esp32s3", "octal"): "八线（R8 / R16 型号）",
    ("esp32s31", None): "八线，自动识别 8 / 16 / 32MB",
    ("esp32c3", None): "不支持",
    ("esp32c5", None): "四线，自动识别 2 / 8MB",
    ("esp32c6", None): "不支持",
    ("esp32c61", None): "四线，自动识别 2 / 8MB",
}

# Espressif modules (and chips with in-package flash used on small boards)
# that each firmware matches, from the ordering information of the datasheets
MODULES = {
    ("esp32", "4m"): "WROOM-32E/32UE-N4 / H4 / N4R2、WROVER-E/IE-N4R8、MINI-1/1U-N4 / H4、PICO-D4",
    ("esp32", "8m"): "WROOM-32E/32UE-N8 / H8 / N8R2、WROVER-E/IE-N8R8、PICO-MINI-02-N8R2、PICO-V3-02",
    ("esp32", "16m"): "WROOM-32E/32UE-N16 / N16R2、WROVER-E/IE-N16R8",
    ("esp32s2", "4m"): "MINI-2/2U-N4 / N4R2、SOLO-2/2U-N4 / H4 / N4R2、MINI-1/1U-N4 / H4 / N4R2、WROOM、WROVER",
    ("esp32s2", "8m"): "SOLO-2-N8（已停产）",
    ("esp32s2", "16m"): "SOLO-2/2U-N16",
    ("esp32s3", "4m-quad"): "WROOM-1/1U-N4 / H4 / N4R2、MINI-1/1U-N4R2",
    ("esp32s3", "4m-octal"): "WROOM-1/1U-N4R8",
    ("esp32s3", "8m-quad"): "WROOM-1/1U-N8 / N8R2、MINI-1/1U-N8、PICO-1-N8R2",
    ("esp32s3", "8m-octal"): "WROOM-1/1U-N8R8、PICO-1-N8R8",
    ("esp32s3", "16m-quad"): "WROOM-1/1U-N16 / N16R2",
    ("esp32s3", "16m-octal"): "WROOM-1/1U-N16R8 / N16R16VA、WROOM-2（N16R8V / N32R8V / N32R16V，32MB 只用前 16MB）",
    ("esp32s31", "8m"): "WROOM-1-N8R16V",
    ("esp32s31", "16m"): "WROOM-1/1U-N16R8V / N16R16V / N16R32V、WROOM-1-N32R16V（32MB 只用前 16MB）",
    ("esp32c3", "4m"): "WROOM-02/02U-N4 / H4、MINI-1/1U-N4 / N4X / H4X、ESP32-C3FH4（SuperMini 等小板）",
    ("esp32c3", "8m"): "WROOM-02/02U-N8、MINI-1-H8X、ESP32-C3FH8X",
    ("esp32c5", "4m"): "WROOM-1/1U-N4、WROOM-1-N4R2、MINI-1/1U-N4",
    ("esp32c5", "8m"): "WROOM-1-N8R2、WROOM-1/1U-N8R8、MINI-1/1U-N8R2",
    ("esp32c5", "16m"): "WROOM-1/1U-N16R2 / N16R8、WROOM-1/1U-N32R8（32MB 只用前 16MB）",
    ("esp32c6", "4m"): "WROOM-1/1U-N4、MINI-1/1U-N4 / H4、ESP32-C6FH4",
    ("esp32c6", "8m"): "WROOM-1/1U-N8、MINI-1/1U-H8、ESP32-C6FH8",
    ("esp32c6", "16m"): "WROOM-1/1U-N16",
    ("esp32c61", "4m"): "MINI-1/1U-N4、ESP32-C61HF4",
    ("esp32c61", "8m"): "WROOM-1/1U-N8R2 / N8R8、MINI-1/1U-N8R8",
    ("esp32c61", "16m"): "WROOM-1U-H16R2",
}


def partition_rows(partitions: Path, size: str) -> list:
    csv = partitions / f"{size}.csv"
    return [[f.strip() for f in line.split(",")] for line in csv.read_text().splitlines()
            if line.strip() and not line.lstrip().startswith("#")]


def has_flm(partitions: Path, size: str) -> bool:
    return any(row[0] == "flm" for row in partition_rows(partitions, size))


def has_ota(partitions: Path, size: str) -> bool:
    return any(len(row) > 2 and row[1] == "app" and row[2].startswith("ota_") for row in partition_rows(partitions, size))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dist", type=Path, help="directory with the packaged .bin files")
    parser.add_argument("partitions", type=Path, nargs="?", default=Path("partitions"),
                        help="directory with the partition tables (default: partitions)")
    parser.add_argument("--download-url", default="", help="base URL the file names link to")
    args = parser.parse_args()
    dist, partitions = args.dist, args.partitions
    base_url = args.download_url.rstrip("/")

    def file_cell(name: str) -> str:
        return f"[`{name}`]({base_url}/{name})" if base_url else f"`{name}`"

    firmware = {}  # (target, size, psram) -> {kind: file name}
    for f in sorted(dist.glob("*.bin")):
        m = NAME_RE.match(f.name)
        if not m:
            print(f"unexpected file name: {f.name}", file=sys.stderr)
            return 1
        firmware.setdefault((m["target"], m["size"], m["psram"]), {})[m["kind"]] = f.name
    if not firmware:
        print(f"no firmware in {dist}", file=sys.stderr)
        return 1

    sizes = {size for _, size, _ in firmware}
    all_flm = all(has_flm(partitions, size) for size in sizes)
    no_ota = sorted((s for s in sizes if not has_ota(partitions, s)), key=lambda s: int(s[:-1]))

    targets = list(TARGETS) + sorted({t for t, _, _ in firmware} - set(TARGETS))
    tools = [(f, *TOOLS[f]) for f in TOOLS if (dist / f).exists()]
    if tools:
        print("## 工具\n")
        print("| 工具 | 下载 | 说明 |")
        print("|---|---|---|")
        for f, name, desc in tools:
            print(f"| {name} | {file_cell(f)} | {desc} |")
        print()

    print("## 固件下载\n")
    print("点芯片名展开固件列表，按模组型号选择：型号里 `N` 后面的数字是 Flash 大小（MB），`R` 后面的是 PSRAM 大小。"
          "没列出的板子按 Flash 大小选；板子的 Flash 比分区表大也能用，只是多出来的空间用不上。\n")
    for target in targets:
        variants = sorted((k for k in firmware if k[0] == target),
                          key=lambda k: (int(k[1][:-1]), [None, "quad", "octal"].index(k[2])))
        if not variants:
            continue
        # One collapsed block per chip, so that the page stays short; the
        # summary lists the flash sizes to help pick the right block
        sizes_mb = " / ".join(dict.fromkeys(k[1][:-1] for k in variants))
        print(f"<details>\n<summary><b>{TARGETS.get(target, target)}</b>（Flash {sizes_mb}MB）</summary>\n")
        flm_header = "" if all_flm else " FLM 分区 |"
        print(f"| Flash | PSRAM |{flm_header} 适用模组 | 完整固件（串口烧录） | OTA 升级 |")
        print("|---|---|" + ("" if all_flm else "---|") + "---|---|---|")
        for key in variants:
            _, size, psram = key
            files = firmware[key]
            variant = size + (f"-{psram}" if psram else "")
            flm = "" if all_flm else (" ✅ 有 |" if has_flm(partitions, size) else " ❌ 没有 |")
            full = file_cell(files["full"]) if "full" in files else "-"
            if "ota" in files:
                ota = file_cell(files["ota"])
            elif not has_ota(partitions, size):
                ota = "不支持（没有 OTA 分区）"
            else:
                ota = "-"
            print(f"| {size[:-1]}MB | {PSRAM.get((target, psram), psram or '-')} |{flm} "
                  f"{MODULES.get((target, variant), '-')} | {full} | {ota} |")
        print("\n</details>\n")

    print("说明：\n")
    print("- **完整固件**（`-full`）包含 bootloader、分区表和应用，用串口烧到地址 `0x0`，例如 "
          "`esptool --chip esp32s3 write-flash 0x0 <文件>`；新板子、换分区表时用它")
    print("- **OTA 升级**（`-ota`）只有应用，在管理后台「固件升级」上传；OTA 不会改分区表，"
          "要选和设备当前分区表（`-8m` / `-16m`）相同的文件")
    if no_ota:
        names = " / ".join(f"`-{s}`" for s in no_ota)
        print(f"- {names} 版本没有 OTA 分区，空间留给了 FLM 分区，只能用串口烧完整固件升级")
    if all_flm:
        print("- 所有固件都带 **FLM 分区**，可以在管理后台上传 CMSIS-Pack 里的烧录算法")
    else:
        print("- **FLM 分区**用来存放上传的 CMSIS-Pack 烧录算法；没有 FLM 分区的固件仍可使用内置的 "
              "STM32F0 / F1 / F3 烧录驱动，只是不能上传其他芯片的 FLM 算法")
    print("- 从旧版本升级：如果设备上的分区表还没有 FLM 分区（旧的 4m / 8m），要用串口烧一次完整固件")
    print("- **ESP32-S3 的 PSRAM**：`-quad` 用于四线 PSRAM 的 R2 型号，`-octal` 用于八线 PSRAM 的 R8 / R16 型号；"
          "没有 PSRAM 的型号两个都能用。选错了只是用不上 PSRAM，固件照常运行")
    print("- 有 PSRAM 时串口透传的缓存更大；没有 PSRAM 的模组也能运行")
    print("- **ESP32-S31** 在 ESP-IDF v6.1 中还是预览支持，固件未经实测")
    print()

    return 0


if __name__ == "__main__":
    sys.exit(main())
