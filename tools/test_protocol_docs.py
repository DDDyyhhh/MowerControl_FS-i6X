"""Check the live firmware version references without touching historical contracts."""
import re
from pathlib import Path

root = Path(__file__).resolve().parents[1]
header = (root / "experiments/ticket03/exp3.h").read_text()
version = re.search(r"^#define\s+EXP3_WIRE_VERSION\s+(0x[0-9a-fA-F]+)", header, re.M)[1]
declaration = re.compile(rf"\bEXP3_WIRE_VERSION\s*=\s*{re.escape(version)}\b")
docs = (
    "README.md",
    "control_chassis/RK3588_CAN协议手册.md",
    "docs/protocols/ch4-fast-wheel-feedback.md",
)

for name in docs:
    doc = root / name
    link = re.search(r"\[双端协议 (0x[0-9a-fA-F]+)\]\(([^)]+)\)", doc.read_text())
    if not link or link[1] != version:
        raise SystemExit(f"{name}：请将现行双端协议链接的版本与 exp3.h 的 {version} 对齐")
    contract = doc.parent / link[2]
    if not contract.is_file() or not declaration.search(contract.read_text()):
        raise SystemExit(f"{name}：请将双端协议链接指向声明 {version} 的契约")

print(f"PASS 当前双端协议文档与固件版本 {version} 一致")
