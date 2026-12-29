"""Builds THIRD-PARTY-NOTICES.txt for the app package: python notices.py [--check]"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
TP = os.path.join(ROOT, "third_party")
OUTPUT = os.path.join(ROOT, "THIRD-PARTY-NOTICES.txt")
RULE = "=" * 78


def read(*parts):
    with open(os.path.join(TP, *parts), "r", encoding="utf-8") as f:
        return f.read().replace("\r\n", "\n")


def body(text):
    return "\n".join(line.rstrip() for line in text.strip("\n").split("\n"))


def readme(name, lines=2):
    """The name, version and source lines of a vendored README.txt."""
    return "\n".join(read(name, "README.txt").split("\n")[:lines])


def find(pattern, text, what, flags=re.M):
    m = re.search(pattern, text, flags)
    if not m:
        raise SystemExit(f"{what} not found")
    return m.group(1)


def stb_mit():
    texts = set()
    for name in ("imstb_truetype.h", "imstb_rectpack.h", "imstb_textedit.h"):
        texts.add(find(r"^ALTERNATIVE A - MIT License\n(.*?)\n-{10,}", read("imgui", name), name, re.M | re.S).strip())
    if len(texts) != 1:
        raise SystemExit("the stb headers differ in their MIT text")
    return texts.pop()


def mit_terms():
    return find(r"^(Permission is hereby granted.*)", read("imgui", "LICENSE.txt"), "MIT terms", re.M | re.S)


def sections():
    imgui_h = read("imgui", "imgui.h")
    draw = read("imgui", "imgui_draw.cpp")
    core = read("Vulkan-Headers", "include", "vulkan", "vulkan_core.h")
    terms = mit_terms()
    proggy = find(r"^// MIT License / (Copyright .*)$", draw, "ProggyClean notice")
    forever = find(r"^// MIT license / (Copyright .*)$", draw, "ProggyForever notice")
    headers = "1.4." + find(r"^#define VK_HEADER_VERSION (\d+)$", core, "VK_HEADER_VERSION")
    return [
        ("Dear ImGui " + find(r'^#define IMGUI_VERSION\s+"([^"]+)"', imgui_h, "IMGUI_VERSION")
         + "\nSource: https://github.com/ocornut/imgui (MIT)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         read("imgui", "LICENSE.txt")),
        ("stb_truetype, stb_rect_pack and stb_textedit by Sean Barrett, as imstb_*.h in Dear ImGui."
         + "\nSource: https://github.com/nothings/stb (MIT or Public Domain; MIT chosen)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         stb_mit()),
        ("ProggyClean font, embedded in Dear ImGui."
         + "\nSource: https://github.com/bluescan/proggyfonts (MIT)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         proggy + "\n\n" + terms),
        ("ProggyForever font (minimal), embedded in Dear ImGui."
         + "\nSource: https://github.com/ocornut/proggyforever (MIT)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         forever.replace(", Copyright", "\nCopyright") + "\n\n" + terms),
        (readme("bcdec") + "\nMIT or Unlicense; MIT chosen.\nUsed in overlay\\chaosgate_overlay.dll.",
         read("bcdec", "LICENSE")),
        (readme("crt-lottes-fast") + "\nUnlicense.\nPorted in the CRT filter of overlay\\chaosgate_overlay.dll.",
         read("crt-lottes-fast", "LICENSE.txt")),
        ("Vulkan-Headers " + headers + " by The Khronos Group Inc."
         + "\nSource: https://github.com/KhronosGroup/Vulkan-Headers (Apache-2.0 OR MIT; MIT chosen)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         read("Vulkan-Headers", "LICENSES", "MIT.txt")),
        ("librashader.h " + find(r"^librashader (\S+),", read("librashader", "README.txt"), "librashader version")
         + ", the librashader C API header by chyyran."
         + "\nSource: https://github.com/SnowflakePowered/librashader (MIT)."
         + "\nUsed in overlay\\chaosgate_overlay.dll.",
         find(r"^(Copyright .*?)\n\*/", read("librashader", "include", "librashader.h"), "librashader.h notice",
              re.M | re.S)),
        (readme("mingw-w64-runtime") + "\nStatically linked into overlay\\chaosgate_overlay.dll.",
         read("mingw-w64-runtime", "COPYING.MinGW-w64-runtime.txt")),
        (readme("vulkan-loader", 1) + "\nSource: https://github.com/KhronosGroup/Vulkan-Loader (Apache-2.0)."
         + "\nShipped as wine\\vulkan-1.dll, with its notices in wine\\VulkanRT-License.txt.",
         read("vulkan-loader", "LICENSE.txt")),
        (readme("unicode-confusables") + "\nUnicode License V3.\nUsed in framework\\ChaosGate.Framework.dll.",
         read("unicode-confusables", "LICENSE.txt")),
        ("Selawik 1.01 by Microsoft."
         + "\nSource: https://github.com/microsoft/Selawik (SIL Open Font License 1.1)."
         + "\nUsed in overlay\\chaosgate_overlay.dll when Segoe UI is not installed.",
         read("selawik", "LICENSE.txt")),
    ]


def render():
    out = ["Third-party software in ChaosGate", ""]
    for head, text in sections():
        out += [RULE, body(head), RULE, "", body(text), "", ""]
    return "\n".join(out).rstrip("\n") + "\n"


def main():
    text = render()
    if "--check" in sys.argv[1:]:
        with open(OUTPUT, "r", encoding="utf-8", newline="") as f:
            if f.read().replace("\r\n", "\n") != text:
                raise SystemExit("THIRD-PARTY-NOTICES.txt is out of date")
        print("THIRD-PARTY-NOTICES.txt is current")
        return
    with open(OUTPUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(f"wrote {len(sections())} sections")


if __name__ == "__main__":
    main()
