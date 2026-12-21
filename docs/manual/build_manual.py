# -*- coding: utf-8 -*-
"""生成并校验《追光者 LumenArc 使用手册》PDF。

用法：
    python docs/manual/build_manual.py              # 生成 HTML + PDF
    python docs/manual/build_manual.py --check <pdf> [--version 1.19.4]

实现要点（字体黑框事故的整改）：
  · 旧管线 tools/manual2pdf 用 Qt offscreen 平台 + QTextDocument 直出 PDF。
     Windows 的 offscreen 插件不读系统字体库（只找 Qt 的 lib/fonts），
     于是全部字形退化成 .notdef 黑框（PDF 里甚至没有任何字体对象）。
  · 现在改走 HTML + Chromium 打印：真实系统字体由浏览器子集嵌入，
    文字可提取、可搜索、跨阅读器一致。
  · 生成后强制校验：有嵌入字体、有可提取中文、版本号与 CMake 一致，
    防止再次把“只有黑框”的 PDF 发出去。
依赖：Pillow、PyMuPDF，以及本机 Chrome / Edge / Playwright Chromium 之一。
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parent.parent

# Windows/GitHub runner 控制台可能是 cp1252：路径里有中文，先统一成 UTF-8
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass


def repo_version() -> str:
    text = (REPO / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\(LumenArc\s+VERSION\s+([0-9][0-9.]*)", text)
    if not m:
        raise SystemExit("无法从 CMakeLists.txt 解析版本号")
    return m.group(1)


def find_browser(explicit: str | None = None) -> str | None:
    """按可靠性顺序找可用的 Chromium 内核浏览器。"""
    for cand in (explicit, os.environ.get("LUMENARC_MANUAL_BROWSER")):
        if cand:
            p = Path(cand)
            if p.is_file():
                return str(p)
            raise SystemExit(f"指定的浏览器不存在：{cand}")

    home = Path.home()
    # 1) Playwright 的 chrome-headless-shell（无窗口、不依赖用户配置）
    bases = [home / "AppData" / "Local" / "ms-playwright",
             home / ".cache" / "ms-playwright"]
    for base in bases:
        if not base.is_dir():
            continue
        for pattern in ("chromium_headless_shell-*/chrome-headless-shell-*/chrome-headless-shell.exe",
                        "chromium_headless_shell-*/chrome-headless-shell-*/headless_shell.exe"):
            found = sorted(glob.glob(str(base / pattern)), reverse=True)
            if found:
                return found[0]

    # 2) 系统 Chrome / Edge（GitHub windows runner 自带 Edge）
    if os.name == "nt":
        roots = [os.environ.get("ProgramFiles", r"C:\Program Files"),
                 os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                 os.environ.get("LOCALAPPDATA", "")]
        rels = [r"Google\Chrome\Application\chrome.exe",
                r"Microsoft\Edge\Application\msedge.exe"]
        for r in roots:
            if not r:
                continue
            for rel in rels:
                p = Path(r) / rel
                if p.is_file():
                    return str(p)
    elif sys.platform == "darwin":
        for p in (Path("/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"),
                  Path("/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge"),
                  Path("/Applications/Chromium.app/Contents/MacOS/Chromium")):
            if p.is_file():
                return str(p)
    else:
        for name in ("google-chrome", "chromium", "chromium-browser", "microsoft-edge"):
            p = shutil.which(name)
            if p:
                return p
    return None


def print_pdf(html: Path, out_pdf: Path, browser: str) -> None:
    """用 Chromium 打印 HTML 为 PDF。"""
    out_pdf.parent.mkdir(parents=True, exist_ok=True)
    tmp_pdf = out_pdf.with_suffix(".tmp.pdf")
    if tmp_pdf.exists():
        tmp_pdf.unlink()

    exe_name = Path(browser).name.lower()
    headless_shell = "headless-shell" in exe_name or exe_name.startswith("headless_shell")
    args = [browser]
    args += ["--headless"] if headless_shell else ["--headless=new"]
    args += ["--disable-gpu", "--no-first-run", "--no-default-browser-check",
             "--disable-extensions", "--no-pdf-header-footer",
             f"--print-to-pdf={tmp_pdf}"]
    with tempfile.TemporaryDirectory(prefix="lumenarc_manual_") as td:
        if not headless_shell:
            args.append(f"--user-data-dir={td}")
        args.append(html.as_uri())
        print("printing:", Path(browser).name, "->", tmp_pdf)
        proc = subprocess.run(args, capture_output=True, timeout=240)
        if proc.returncode != 0 or not tmp_pdf.exists():
            msg = (proc.stdout + proc.stderr).decode("utf-8", "replace")
            raise SystemExit("浏览器打印 PDF 失败（exit %s）:\n%s"
                             % (proc.returncode, msg[-2000:]))
    os.replace(tmp_pdf, out_pdf)


def validate_pdf(pdf: Path, version: str) -> None:
    """闸门：字体真的嵌入、中文真的可读，且版本号对得上。"""
    try:
        import pymupdf
    except ImportError as e:
        raise SystemExit("缺少 PyMuPDF（pip install pymupdf）: %s" % e)
    if not pdf.is_file():
        raise SystemExit(f"PDF 不存在：{pdf}")
    doc = pymupdf.open(str(pdf))
    fonts = sorted({f[3] for p in doc for f in p.get_fonts() if len(f) > 3 and f[3]})
    text = "\n".join(p.get_text() for p in doc)
    flat = "".join(text.split())
    errors = []

    if doc.page_count < 5:
        errors.append(f"页数异常：{doc.page_count}")
    if not fonts:
        errors.append("PDF 内没有任何嵌入字体（疑似黑框字形）")
    if len(flat) < 3000:
        errors.append(f"可提取文字过少：{len(flat)} 字符（疑似纯图片/纯轮廓）")
    for needle in ("追光者", "LumenArc", "使用手册", "适用版本", f"v{version}",
                   "接入", "整备", "校时", "分析", "产出", "交付"):
        if needle not in flat:
            errors.append(f"缺少关键字：{needle}")
    if "\ufffd" in text:
        errors.append("文本包含替换字符 U+FFFD")
    if errors:
        raise SystemExit("%s 校验失败：\n  - %s\n  - 字体: %s\n  - 文字: %d 字符, %d 页"
                         % (pdf, "\n  - ".join(errors), fonts[:8] or "(无)",
                            len(flat), doc.page_count))
    print(f"OK: {pdf}")
    print(f"  pages={doc.page_count}  chars={len(flat)}  size={pdf.stat().st_size} bytes")
    print(f"  fonts={fonts[:8]}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser", help="Chrome/Edge/Chromium 可执行文件路径")
    ap.add_argument("--check", metavar="PDF", help="只校验已有 PDF，不重新生成")
    ap.add_argument("--version", help="校验时使用的版本号（默认从 CMakeLists 读取）")
    ap.add_argument("--out", default=str(ROOT / "LumenArc使用手册.pdf"))
    args = ap.parse_args()

    version = args.version or repo_version()
    out_pdf = Path(args.check or args.out).resolve()
    if args.check:
        validate_pdf(out_pdf, version)
        return

    sys.path.insert(0, str(ROOT))
    # 配图由 src/ 截图裁剪生成（img/ 为构建产物，不入库）
    subprocess.run([sys.executable, str(ROOT / "make_figures.py")], check=True)
    import make_manual  # noqa: E402
    make_manual.build()

    browser = find_browser(args.browser)
    if not browser:
        raise SystemExit(
            "找不到 Chrome/Edge/Chromium。请设置 LUMENARC_MANUAL_BROWSER 或用 --browser 指定；"
            "CI 上 windows runner 自带 Edge。")
    print_pdf(ROOT / "LumenArc使用手册.html", out_pdf, browser)
    validate_pdf(out_pdf, version)


if __name__ == "__main__":
    main()
