# 外置 `assets` 资源仓库与更新指南

> [!IMPORTANT]
> **双私有仓库分离原则**：引擎代码仓库仅管理 C/C++ 源码与构建脚本（已在 `.gitignore` 中忽略 `assets/`）；全部角色与背景资源独立托管在**第二个 GitHub 私有仓库**（直接对应本地运行目录 `D:\MFiles\NekoDesktop\assets`）。
> 这种双仓架构使改代码无需重传 `800 MB` 素材、更替角色/背景无需重编 `NekoMote.exe`，换新电脑只需将资源仓库直接 `git clone` 到 `NekoMote.exe` 同级的 `assets` 目录即可一键运行。

---

## 1. 外置 `assets` 标准目录结构

`AssetCatalog::scan` 启动时会自动扫描 `assets/` 下的三个子目录（`characters/`、`backgrounds/`、`icons/`）：

```text
assets/
├── icons/
│   └── toggle.png                          # 控制面板浮动入口图标 & 系统托盘自定义图标 (RGBA PNG)
│
├── characters/
│   ├── characters.json                     # 可选：全局角色中文显示名称字典
│   └── <角色分组ID>/                        # 如 chocola, vanilla, azuki, coconut, maple, cinnamon, milk, fraise
│       ├── audio/                          # 该角色分组共享的语音包（供各服装变体按相对路径引用）
│       │   ├── voice_001.flac
│       │   └── ...
│       └── <服装变体ID>/                    # 如 casual, maid, wintermaid 等（目录名不可为 audio）
│           ├── model.nkm                   # 必需：编译后的二进制模型容器（含网格、时间轴与变形器）
│           ├── session.nks.json            # 必需：交互会话定义（待机动作、视线参数、触摸椭圆与语音反应）
│           ├── meta.json                   # 可选：变体元数据（中文显示名、底部截断线 cutoff_y、排序、隐藏标记）
│           └── textures/                   # 模型引用的 RGBA PNG 图集纹理（路径与 model.nkm 记录一致）
│               └── atlas_00.png
│
└── backgrounds/
    ├── background.json                     # 可选：静态背景中文显示名称字典
    ├── room_day.png                        # 静态背景图片（支持 .png / .PNG）
    └── dynamic/                            # 可选：按现实系统时间自动切换的分时段动态背景
        ├── background.json                 # 可选：动态背景组中文显示名称字典
        └── <动态背景组ID>/
            ├── meta.json                   # 时段切分配置（HH:MM -> 对应 PNG 文件名）
            ├── morning.png
            ├── dusk.png
            └── night.png
```

---

## 2. 元数据 JSON 格式规范

### 2.1 角色分组标题映射

内置角色分组会自动映射为简体中文标题（定义于 `src/application/catalog.cpp`）：

| 目录名 (`<角色分组ID>`) | 面板显示分组名 |
| :--- | :--- |
| `chocola` | 巧克力 |
| `vanilla` | 香草 |
| `azuki` | 红豆 |
| `coconut` | 椰子 |
| `maple` | 枫 |
| `cinnamon` | 桂 |
| `milk` | 牛奶 |
| `fraise` | 草莓 |
| 其他自定义目录名 | 直接显示该目录名 |

### 2.2 角色变体 `meta.json`（位于 `characters/<分组>/<变体>/meta.json`）

```json
{
  "display_name": "日常便服",
  "cutoff_y": 420.0,
  "order": 10,
  "hidden": false
}
```

- `display_name`：支持直接填简体中文字符串（如 `"日常便服"`），也完全兼容多语言对象格式 `{"zh-CN": "日常便服", "ja": "..."}`（引擎按 `zh-CN` → `zh-TW` → `en` → `ja` 优先级自动提取）。
- `cutoff_y`（可选浮点数）：半身立绘底部裁剪基准线坐标，开启“适配屏幕”时用于将角色下沿自然贴合屏幕底部。
- `order`（可选整数，默认 `0`）：同一角色分组内的菜单排列顺序，数值越小越靠前。
- `hidden`（可选布尔值，默认 `false`）：设为 `true` 时在侧边栏菜单中隐藏该变体。

### 2.3 全局角色名称字典 `characters/characters.json`（可选）

当某个变体未在自身 `meta.json` 中指定 `display_name` 时，会回退查找 `characters/characters.json`：

```json
{
  "chocola/maid": "女仆装",
  "vanilla/casual": {
    "zh-CN": "休闲服"
  }
}
```

### 2.4 静态与动态背景配置

1. **静态背景名称字典**（`backgrounds/background.json`，键名为带扩展名的文件名）：
   ```json
   {
     "bakery_front.png": "蛋糕店正门",
     "living_room.png": "客厅"
   }
   ```
2. **分时段动态背景**（`backgrounds/dynamic/<组名>/meta.json`）：
   引擎每帧检查系统本地时间，跨入新时段时自动平滑淡入下一张背景图：
   ```json
   {
     "phases": [
       { "start": "06:00", "file": "morning.png" },
       { "start": "16:30", "file": "sunset.png" },
       { "start": "19:00", "file": "night.png" }
     ]
   }
   ```
   动态背景组的中文名称可在 `backgrounds/dynamic/background.json` 中按 `<组名>` 配置。

---

## 3. 日常更新外置 `assets` 与 Git 私有库同步

`D:\MFiles\NekoDesktop\assets` 本身即是一个独立的 Git 仓库（内含 `.gitattributes` 为 `.png`/`.flac`/`.nkm` 禁用冗余 delta 压缩，单文件均 `< 4 MB` 无需开启 Git LFS）：

- **新增静态背景**：直接将 `.png` 图片放入 `D:\MFiles\NekoDesktop\assets\backgrounds\`，如需自定义中文名则在 `background.json` 添加一行映射，重启 `NekoMote.exe` 即出现在“切换背景”列表中。
- **新增或替换角色变体**：将包含 `model.nkm`、`session.nks.json` 及配套纹理的文件夹放入 `assets\characters\<分组ID>\<变体ID>\`，重启 `NekoMote.exe` 自动加载。
- **自定义面板与托盘图标**：替换 `assets\icons\toggle.png`（推荐 `64×64` 或 `128×64` 以上带透明通道的 RGBA PNG）。
- **提交并推送资源更新**：
  ```powershell
  cd D:\MFiles\NekoDesktop\assets
  git add -A
  git commit -m "feat: 更新角色或背景资源"
  git push
  ```
- **在新电脑一键克隆部署资源目录**：
  ```powershell
  git clone --depth 1 https://github.com/<你的用户名>/<资源私有仓库名>.git D:\MFiles\NekoDesktop\assets
  ```

---

## 4. 使用离线工具导入与优化资源

当使用 `win32-portable` 或 `win32-dev` 预设编译时，`build/<preset>/bin/` 下会产出完整的离线资源工具链：

| 工具可执行文件 / 脚本 | 功能说明 |
| :--- | :--- |
| `nekomote_import.exe` | 将原始 E-mote 导出的 JSON / `.resx.json` 与纹理图集编译打包为原生 `.nkm` 模型目录 |
| `tools/import_session/import_session.py` | 生成标准交互会话配置 `session.nks.json` 并组织角色语音引用路径 |
| `nekomote_audio_convert.exe` | 将原始音频转换为带预计算口型同步包络兼容校验的 `.flac` 压缩音频 |
| `nekomote_png_recompress.exe` | 无损重压缩角色图集与背景 `.png`（优化透明像素与 deflate 压缩率，减小资源包体积） |
| `nekomote_model_convert.exe` | 在旧版模型格式与当前紧凑二进制 `.nkm` 容器格式之间执行无损迁移 |
| `tools/import_all_assets.py` | 批量转换整个源素材目录并经 Windows `MoveFileExW` 原子发布至目标 `assets/` 目录 |

示例：对新增的 PNG 背景或图集执行无损体积压缩：

```powershell
.\build\win32-portable\bin\nekomote_png_recompress.exe path\to\input.png path\to\output.png
```
