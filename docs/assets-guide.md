# 外置 `assets` 资源仓库与更新指南

> [!IMPORTANT]
> **双私有仓库分离原则**：引擎代码仓库仅管理 C/C++ 源码与构建脚本（已在 `.gitignore` 中忽略 `assets/`）；全部角色与背景资源独立托管在**第二个 GitHub 私有仓库**（直接对应本地运行目录 `D:\MFiles\NekoDesktop\assets`）。
> 这种双仓架构使改代码无需重传 `800 MB` 素材、更替角色/背景无需重编 `NekoMote.exe`，换新电脑只需将资源仓库直接 `git clone` 到 `NekoMote.exe` 同级的 `assets` 目录即可一键运行。

---

## 1. 外置 `assets` 标准目录结构

`AssetCatalog::scan` 启动时会自动扫描 `assets/` 下的三个子目录（`characters/`、`backgrounds/`、`icons/`）：

```text
assets/
├── names.json                              # 推荐：统一外置中文名称配置（角色分组名、全部角色变体、静态与动态背景中文名）
├── icons/
│   └── toggle.png                          # 控制面板浮动入口图标 & 系统托盘自定义图标 (RGBA PNG)
│
├── characters/
│   ├── characters.json                     # 可选兼容：旧版全局角色名称字典（优先级低于 assets/names.json）
│   └── <角色分组ID>/                        # 如 chocola, vanilla, azuki, coconut, maple, cinnamon, milk, fraise 或任意自定义分组
│       ├── audio/                          # 该角色分组共享的语音包（供各服装变体按相对路径引用）
│       │   ├── voice_001.flac
│       │   └── ...
│       └── <服装变体ID>/                    # 如 casual, maid, wintermaid 等（目录名不可为 audio）
│           ├── model.nkm                   # 必需：编译后的二进制模型容器（含网格、时间轴与变形器）
│           ├── session.nks.json            # 必需：交互会话定义（待机动作、视线参数、触摸椭圆与语音反应）
│           ├── meta.json                   # 可选：变体元数据（底部截断线 cutoff_y、排序、隐藏标记、备选显示名）
│           └── textures/                   # 模型引用的 RGBA PNG 图集纹理（路径与 model.nkm 记录一致）
│               └── atlas_00.png
│
└── backgrounds/
    ├── background.json                     # 可选兼容：旧版静态背景名称字典（优先级低于 assets/names.json）
    ├── room_day.png                        # 静态背景图片（支持 .png / .PNG）
    └── dynamic/                            # 可选：按现实系统时间自动切换的分时段动态背景
        ├── background.json                 # 可选兼容：旧版动态背景组名称字典（优先级低于 assets/names.json）
        └── <动态背景组ID>/
            ├── config.json                 # 时段切分配置（HH:MM -> 对应 PNG 文件名与淡入时长）
            ├── morning.png
            ├── dusk.png
            └── night.png
```

---

## 2. 元数据与中文名称配置规范

### 2.1 统一外置中文名称配置文件 `assets/names.json`（推荐）

全部角色分组标题、角色变体名、静态背景名与动态背景名现已外置至根目录单个配置文件 `assets/names.json`（自动兼容 Windows 记事本带 UTF-8 BOM 的保存格式）：

```json
{
  "version": 1,
  "character_groups": {
    "chocola": "巧克力",
    "vanilla": "香草",
    "shigure": "时雨"
  },
  "characters": {
    "chocola/maid": "女仆·原版",
    "shigure/kimono": "和服·原版"
  },
  "backgrounds": {
    "BG_24A.png": "巧克力与香子兰卧室",
    "my_custom_room": "自定义房间"
  },
  "dynamic_backgrounds": {
    "BG_01": "La Soleil 初版正门"
  }
}
```

- **新增任意角色分组无需重新编译程序**：在 `character_groups` 添加 `"<目录名>": "<中文分组名>"` 即可立即在侧边栏显示自定义中文分组标题。
- **静态背景键名同时支持带扩展名与不带扩展名**：如 `"my_room.png"` 与 `"my_room"` 均可自动匹配 `backgrounds/my_room.png`。
- **名称查找优先级（100% 向下兼容旧资源包）**：
  - 角色分组名：`assets/names.json["character_groups"]` → `assets/characters/groups.json` → 内置 8 位默认角色名 → 原始目录名；
  - 角色变体名：`assets/names.json["characters"]` → `characters/<分组>/<变体>/meta.json["display_name"]` → `assets/characters/characters.json` → 原始变体 ID；
  - 静态背景名：`assets/names.json["backgrounds"]` → `assets/backgrounds/background.json` → 原始文件名；
  - 动态背景名：`assets/names.json["dynamic_backgrounds"]` → `assets/names.json["backgrounds"]` → `assets/backgrounds/dynamic/background.json` → 原始目录名。

### 2.2 角色变体 `meta.json`（位于 `characters/<分组>/<变体>/meta.json`）

```json
{
  "display_name": "日常便服",
  "cutoff_y": 420.0,
  "order": 10,
  "hidden": false
}
```

- `display_name`（可选）：当 `assets/names.json` 未定义该角色名称时作为备选显示名，支持直接填简体中文字符串或 `{"zh-CN": "..."}` 多语言对象。
- `cutoff_y`（可选浮点数）：半身立绘底部裁剪基准线坐标，开启“适配屏幕”时用于将角色下沿自然贴合屏幕底部。
- `order`（可选整数，默认 `0`）：同一角色分组内的菜单排列顺序，数值越小越靠前。
- `hidden`（可选布尔值，默认 `false`）：设为 `true` 时在侧边栏菜单中隐藏该变体。

### 2.3 静态与动态背景配置

1. **新增静态背景**：将 `.png` 图片放入 `assets/backgrounds/`，在 `assets/names.json` 的 `"backgrounds"` 中添加一行 `"文件名.png": "中文名称"`（或省略 `.png`），重启即生效。
2. **新增分时段动态背景**（`backgrounds/dynamic/<组名>/config.json`）：
   引擎每帧检查系统本地时间，跨入新时段时自动平滑淡入下一张背景图，并在 `assets/names.json` 的 `"dynamic_backgrounds"` 中配置中文名：
   ```json
   {
     "transition_seconds": 1.8,
     "phases": [
       { "start": "06:00", "image": "morning.png" },
       { "start": "16:30", "image": "sunset.png" },
       { "start": "19:00", "image": "night.png" }
     ]
   }
   ```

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
