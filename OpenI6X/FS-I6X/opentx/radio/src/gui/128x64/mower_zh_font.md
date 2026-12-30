# Mower UI Subset 11

FS-i6X 的中文主界面、维护入口、调试信息和确认弹窗共用这套字库。固件直接编译 `mower_zh_font.h`，构建时无需下载原字体。

## 字形和存储

中文使用 [Noto Sans Mono CJK SC Regular](https://github.com/notofonts/noto-cjk/tree/main/Sans/Mono)，源文件为 `NotoSansMonoCJKsc-Regular.otf`，face index 为 0。文件 SHA256 为 `ec04cc376b34887cedbdf84074e2e226ed2761eeabdcb9173fc1dd7bfd153ef7`。许可证为 SIL Open Font License 1.1，全文见 [mower_zh_font.LICENSE](mower_zh_font.LICENSE)。

生成器以 11 px 字号、基线 y=10 和灰度阈值 80 栅格化 146 个中文字符。每字宽 11 像素、高 11 像素，界面行高仍为 12 像素。ASCII 沿用 LCD 原生字体，字符间距为 6 像素。

字模按列连续存放。每列 11 位，低位对应顶部像素。146 个字形共占 17,666 位，向上取整为 2,209 字节。末尾再补一个零字节，供绘制器从任意位偏移读取连续三个字节。位图共 2,210 字节，另有按编码排序的字形索引。

## 更新字库

在仓库根目录，用安装了 Pillow 的 Python 运行以下命令。将字体路径替换为本机的源文件路径。

```bash
python3 tools/generate_mower_zh_font.py NotoSansMonoCJKsc-Regular.otf
python3 tools/generate_mower_zh_font.py NotoSansMonoCJKsc-Regular.otf --check
python3 tools/test_blade_ok_ui.py
```

第一条命令根据 `mower_user_ui.h` 中的中文字符串更新头文件。第二条检查缺字、裁切和生成结果。第三条回放界面并检查文字与像素边界。
