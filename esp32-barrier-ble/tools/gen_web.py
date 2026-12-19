# Собирает web/*.html в web_ui.h: минификация пробелов + gzip, чтобы страницы занимали меньше флеша.
# Запускается PlatformIO перед сборкой (extra_scripts) и руками: python tools/gen_web.py
import gzip, os, re, sys

# Под SCons (extra_scripts) __file__ не определён: берём корень проекта из окружения PlatformIO.
try:
    ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
except NameError:
    Import("env")  # noqa: F821  (предоставляется SCons)
    ROOT = env.subst("$PROJECT_DIR")  # noqa: F821
PAGES = {"index.html": "INDEX_HTML_GZ", "login.html": "LOGIN_HTML_GZ"}

def minify(html: str) -> str:
    out = []
    for line in html.split("\n"):
        s = line.strip()
        if not s or s.startswith("<!--"):
            continue
        out.append(s)
    return "\n".join(out)

def main():
    parts = ["#pragma once", "#include <pgmspace.h>", "// Сгенерировано tools/gen_web.py из web/*.html. Не править руками.", ""]
    total_raw = total_gz = 0
    for fname, sym in PAGES.items():
        path = os.path.join(ROOT, "web", fname)
        raw = open(path, encoding="utf-8").read()
        mini = minify(raw).encode("utf-8")
        gz = gzip.compress(mini, compresslevel=9, mtime=0)
        total_raw += len(mini); total_gz += len(gz)
        body = ",".join(str(b) for b in gz)
        parts.append(f"// {fname}: {len(mini)} -> {len(gz)} bytes gzip")
        parts.append(f"static const size_t {sym}_LEN = {len(gz)};")
        parts.append(f"static const uint8_t {sym}[] PROGMEM = {{{body}}};")
        parts.append("")
    dst = os.path.join(ROOT, "web_ui.h")
    new = "\n".join(parts)
    old = open(dst, encoding="utf-8").read() if os.path.exists(dst) else ""
    if new != old:
        open(dst, "w", encoding="utf-8").write(new)
        print(f"web_ui.h: {total_raw} -> {total_gz} bytes gzip (обновлён)")
    else:
        print(f"web_ui.h: без изменений ({total_gz} bytes gzip)")

main()
