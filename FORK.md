# Fork 说明

[LewisOrton/tailremote](https://github.com/LewisOrton/tailremote) 的个人 fork，非官方版本。许可证 AGPL-3.0-only。

## 改动（仅 Linux）

- 无 GPU 编码器时使用 libx264 软件编码（`linux/src/encoder/tr_encoder_x264.c`），上限 30 fps / Level 3.1
- Web 首屏：内联加载画面与失败重试、esbuild 合并 JS、gzip、ETag
- 主机剪贴板变化时通知浏览器（`linux/src/host/tr_clipboard_watch.c`，基于 `wl-paste --watch`），远程复制的文字可写入本地剪贴板
- systemd 服务改为 `WantedBy=graphical-session.target`（适配 UWSM）
- 默认不检查更新；设置 `TAILREMOTE_UPDATE_URL` 才会检查

## 构建安装

```sh
sudo pacman -S --needed base-devel cmake ninja pkgconf wayland-protocols python npm x264

npm install --prefix .build/tools/esbuild --no-save --ignore-scripts esbuild@0.28.2
export ESBUILD_PATH="$PWD/.build/tools/esbuild/node_modules/@esbuild/linux-x64/bin/esbuild"
export ESBUILD_VERSION=0.28.2 TAILREMOTE_SRC_DIR="$PWD"

mkdir -p .build/package && cp linux/packaging/arch/* .build/package/ && cd .build/package
sed -i 's/^pkgver=.*/pkgver=2.3.0/' PKGBUILD
makepkg -si
systemctl --user enable --now tailremote-host.service
```
