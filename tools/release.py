#!/usr/bin/env python3
"""Сборка релизных прошивок UMNI Uni для всех профилей из configs/.

Запуск из окружения, в котором активирован ESP-IDF (idf.py в PATH):

    python tools/release.py            # инкрементальная сборка
    python tools/release.py --clean    # полная пересборка с нуля

Результат: releases/<профиль>-<версия>.bin
Каждый профиль собирается в собственном каталоге build-<профиль>/ со своим sdkconfig.
"""

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CONFIGS = ROOT / "configs"
RELEASES = ROOT / "releases"
PARTITIONS = ROOT / "partitions-coredump.csv"
PROFILE_PREFIX = "sdkconfig.defaults."
SERVICE_BINS = {"bootloader.bin", "partition-table.bin", "ota_data_initial.bin"}
VERSION_RE = re.compile(r'^CONFIG_UMNI_FW_VERSION="([^"]+)"', re.MULTILINE)


def find_profiles():
    return sorted(
        p.name[len(PROFILE_PREFIX):]
        for p in CONFIGS.glob(PROFILE_PREFIX + "*")
        if p.is_file()
    )


def ota_slot_size():
    for line in PARTITIONS.read_text(encoding="utf-8").splitlines():
        fields = [f.strip() for f in line.split(",")]
        if line.lstrip().startswith("#") or len(fields) < 5:
            continue
        if fields[0] == "ota_0":
            return int(fields[4], 0)
    raise RuntimeError("ota_0 не найден в partitions-coredump.csv")


def read_version(build_dir):
    match = VERSION_RE.search((build_dir / "sdkconfig").read_text(encoding="utf-8"))
    if not match:
        raise RuntimeError("CONFIG_UMNI_FW_VERSION не найден в sdkconfig")
    return match.group(1)


def find_app_bin(build_dir):
    bins = [p for p in build_dir.glob("*.bin") if p.name not in SERVICE_BINS]
    if len(bins) != 1:
        names = [p.name for p in bins]
        raise RuntimeError(f"ожидался один app-бинарник в {build_dir.name}, найдено: {names}")
    return bins[0]


def build_profile(idf, profile, clean, slot_size):
    build_dir = ROOT / f"build-{profile}"
    if clean and build_dir.exists():
        shutil.rmtree(build_dir)

    cmd = [
        idf,
        "-B", str(build_dir),
        "-D", f"SDKCONFIG={build_dir / 'sdkconfig'}",
        "-D", f"UMNI_DEVICE={profile}",
        "build",
    ]
    subprocess.run(cmd, cwd=ROOT, check=True)

    version = read_version(build_dir)
    app_bin = find_app_bin(build_dir)
    size = app_bin.stat().st_size
    if size > slot_size:
        raise RuntimeError(
            f"образ {size} байт больше OTA-слота {slot_size} байт"
        )

    target = RELEASES / f"{profile}-{version}.bin"
    shutil.copyfile(app_bin, target)
    return target, size, slot_size


def check_lock_file():
    try:
        result = subprocess.run(
            ["git", "status", "--porcelain", "--", "dependencies.lock"],
            cwd=ROOT, capture_output=True, text=True, check=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return
    if result.stdout.strip():
        print("ВНИМАНИЕ: dependencies.lock изменён. Проверьте diff перед коммитом.")


def main():
    parser = argparse.ArgumentParser(description="Сборка релизных прошивок UMNI Uni")
    parser.add_argument(
        "--clean", action="store_true",
        help="удалить build-<профиль>/ перед сборкой (полная пересборка)",
    )
    args = parser.parse_args()

    idf = shutil.which("idf.py")
    if not idf:
        sys.exit("idf.py не найден в PATH. Активируйте окружение ESP-IDF.")

    profiles = find_profiles()
    if not profiles:
        sys.exit(f"Профили не найдены в {CONFIGS}")

    slot_size = ota_slot_size()
    RELEASES.mkdir(exist_ok=True)

    results = []
    for profile in profiles:
        print(f"\n===== {profile} =====")
        try:
            target, size, slot = build_profile(idf, profile, args.clean, slot_size)
            results.append((profile, "OK", f"{target.name}, {size / 1024:.0f} КБ "
                                           f"({size * 100 // slot}% слота)"))
        except (subprocess.CalledProcessError, RuntimeError) as e:
            results.append((profile, "ОШИБКА", str(e)))

    print("\n===== Итог =====")
    for profile, status, detail in results:
        print(f"{status:8} {profile:16} {detail}")

    check_lock_file()

    if any(status != "OK" for _, status, _ in results):
        sys.exit(1)


if __name__ == "__main__":
    main()
