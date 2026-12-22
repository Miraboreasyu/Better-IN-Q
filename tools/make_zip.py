# -*- coding: utf-8 -*-
# 打发布包（狩技盒子拖进去就能装，也可以直接解压到游戏根目录）。
#   py -3 tools/make_zip.py [输出目录] [文件名后缀]
#   例：py -3 tools/make_zip.py out -exitfix  →  Better-IN-Q v0.7.5.2-exitfix.zip
#
# zip 根目录是 nativePC\，文件名就是盒子里显示的 mod 名。
# 不带配置文件：插件第一次运行自己生成 BetterINQ.ini，这样它不归盒子管，
# 以后用盒子更新/卸载都不会冲掉玩家改过的设置。
import hashlib, os, sys, zipfile

VER = 'v0.7.5.2'
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
OUT_DIR = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'out')
SUFFIX = sys.argv[2] if len(sys.argv) > 2 else ''
ZIP = os.path.join(OUT_DIR, 'Better-IN-Q %s%s.zip' % (VER, SUFFIX))

PLUG = 'nativePC/plugins/'

with open(os.path.join(ROOT, 'out', 'BetterINQ.dll'), 'rb') as fp:
    dll_bytes = fp.read()

FILES = [
    # 仅包含游戏实际加载的文件（说明与第三方许可保留在仓库 docs/ 与 third_party/ 中）
    (PLUG + 'BetterINQ.dll', dll_bytes),
]

os.makedirs(OUT_DIR, exist_ok=True)
if os.path.exists(ZIP):
    os.remove(ZIP)
with zipfile.ZipFile(ZIP, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for name, data in FILES:
        z.writestr(name, data)

# ---- 回读校验 ----
bad = 0
with zipfile.ZipFile(ZIP) as z:
    names = z.namelist()
    print('%s  %.2f MB' % (os.path.basename(ZIP), os.path.getsize(ZIP) / 1048576.0))
    for n in names:
        print('  %-48s %9d' % (n, z.getinfo(n).file_size))
    for name, data in FILES:
        if name not in names:
            print('!! 少了 %s' % name); bad += 1
        elif hashlib.sha256(z.read(name)).digest() != hashlib.sha256(data).digest():
            print('!! 内容对不上 %s' % name); bad += 1
    if any(n.lower().endswith(('.ini', '.txt', '.md')) for n in names):
        print('!! 混进了非游戏加载文件'); bad += 1
    if z.testzip() is not None:
        print('!! zip 自检失败'); bad += 1
    dll = z.read(PLUG + 'BetterINQ.dll')
    if VER[1:].encode() not in dll or 'Better-IN-Q'.encode('utf-8') not in dll:
        print('!! DLL 里找不到版本号 %s，是不是没重新编译' % VER[1:]); bad += 1

print('\n%s' % ('有问题' if bad else '打包完成，内容逐个校验通过'))
sys.exit(1 if bad else 0)
