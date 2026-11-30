# 离线资源处理与诊断工具集 (`tools/`)

本目录包含用于构建外置 `assets` 资源包、转换 E-mote 模型容器、编码硬件 `BC7` 块压缩纹理及校验运行时一致性的离线工具与辅助脚本。

> [!NOTE]
> `win32-release` 预设默认关闭离线工具构建（`NEKOMOTE_BUILD_TOOLS=OFF`），仅编译纯净单文件壁纸主程序 `NekoDesktop.exe`。如需编译以下 C++ 工具，请使用 `win32-portable` 或 `win32-dev` 预设。

---

## 1. C++ 离线转换与构建工具

| 子目录 | 编译产物 | 功能说明 |
| :--- | :--- | :--- |
| `import_emote/` | `nekomote_import.exe` | 将 E-mote 编辑器或 `FreeMote` 导出的 `<model.json>` + `<model.resx.json>` 一键导入打包为 `.nkm` 二进制模型容器、`.bc7` 压缩纹理与 `session.nks.json`，并自动注册至 `assets/names.json` |
| `bc7_convert/` | `nekomote_bc7_convert.exe` | 将 RGBA `.png` 角色图集与背景图像转换为 4×4 对齐裁剪 + Alpha 占用网格预烘焙 + `zlib` 封装的硬件 `BC7`（`NKBC7`）压缩纹理 |
| `audio_convert/` | `nekomote_audio_convert.exe` | 将原始语音音频转换为高压缩率 `.flac` 并校验口型同步包络兼容性 |
| `png_recompress/` | `nekomote_png_recompress.exe` | 剥离 PNG 冗余元数据块并执行无损最优滤波重压缩 |
| `model_convert/` | `nekomote_model_convert.exe` | 在旧版模型容器与当前紧凑 `.nkm` Schema 之间执行无损升级迁移 |

---

## 2. 几何、会话与渲染诊断探针

| 子目录 | 编译产物 | 功能说明 |
| :--- | :--- | :--- |
| `runtime_audit/` | `nekomote_runtime_audit.exe` | 对源模型执行离线多步物理与时间轴采样审计，输出结构化 JSON 报告 |
| `anchor_audit/` | `nekomote_anchor_audit.exe` | 对比参考锚点与运行时变换矩阵数值精度 |
| `pose_probe/` | `nekomote_pose_probe.exe` | 采样并导出指定姿态参数下的网格顶点与变形数据 |
| `playback_probe/` | `nekomote_playback_probe.exe` | 验证动画片段播放、循环与状态过渡时序 |
| `session_probe/` | `nekomote_session_probe.exe` | 检查 `session.nks.json` 触摸区域、视线追踪与待机触发规则 |
| `audio_probe/` | `nekomote_audio_probe.exe` | 音频流解码与口型 RMS 包络诊断工具（需启用 `NEKOMOTE_BUILD_PLAYER`） |
| `frame_render/` | `nekomote_frame_render.exe` | 单帧离屏/窗口观察渲染工具（需启用 `NEKOMOTE_BUILD_PREVIEW`） |

---

## 3. Python 批处理与迁移辅助脚本

| 脚本路径 | 用途说明 |
| :--- | :--- |
| `import_all_assets.py` | 按源目录索引批量事务导入全部角色模型、共享语音并原子发布至目标 `assets/` 目录 |
| `import_all_test.py` | 在临时沙盒目录中演练全量模型导入流程并输出校验报告（不修改正式 `assets/`） |
| `import_backgrounds.py` | 批量导入静态与分时段动态背景图片并可选调用 `nekomote_png_recompress` 压缩 |
| `import_session/import_session.py` | 生成标准交互会话描述文件 `session.nks.json` |
| `model_container.py` / `asset_resources.py` | `.nkm` 二进制容器解析、SHA-256 资产账本校验与角色共享语音归集公共模块 |
| `migrate_*.py` | 历史资源格式（旧版模型、音频、PNG 元数据、旧版偏好配置）离线迁移脚本 |
