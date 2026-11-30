# 外置 `assets` 资源仓库与更新指南

> [!IMPORTANT]
> **代码与资源双仓库解耦设计**：
> - 主程序代码仓库（https://github.com/mitangest/NekoDesktop.git）仅管理 C/C++ 源码与构建脚本（已在 `.gitignore` 中忽略 `assets/`）；
> - 全部角色模型、压缩图集、语音与背景资源独立托管于外置资源仓库 **https://github.com/mitangest/NekoDesktop-Assets.git**。
>
> 部署时只需将外置资源仓库克隆到 `NekoDesktop.exe` 同级的 `assets` 目录即可一键运行，修改代码无需重传大体积素材，扩充角色或壁纸也无需重新编译 `NekoDesktop.exe`。

---

## 1. 外置 `assets` 标准目录结构

`AssetCatalog::scan` 启动时会自动扫描 `assets/` 下的三个子目录（`characters/`、`backgrounds/`、`icons/`）：

```text
assets/
├── names.json                              # 统一外置中文名、动态壁纸时间表与版本校验（assets_version: "v0.10.x"）
├── icons/
│   └── toggle.png                          # 控制面板浮动入口图标 & 系统托盘自定义图标 (RGBA PNG)
│
├── characters/
│   └── <大类ID>/                            # 如 nekopara，或任意新增的自制模型大类（如 custom）
│       ├── names.json                      # 可选：该大类独立的局部名称/时段配置
│       ├── <角色分组ID>/                    # 多服装角色分组（如 chocola, vanilla）
│       │   ├── audio/                      # 角色共享语音包（*.flac）
│       │   └── <服装变体ID>/                # 如 casual, maid 等
│       │       ├── model.nkm               # 必需：二进制模型容器
│       │       ├── session.nks.json        # 必需：交互会话定义
│       │       ├── meta.json               # 可选：cutoff_y、排序、隐藏标记、备选显示名
│       │       └── textures/               # 硬件 BC7 图集（0.bc7，亦兼容 0.png）
│       │           └── 0.bc7
│       └── <单套模型ID>/                    # 亦支持无多套服装的单层自制模型直接置于大类下
│           ├── model.nkm
│           ├── session.nks.json
│           └── textures/0.bc7
│
└── backgrounds/
    └── <大类ID>/                            # 如 nekopara，支持与任意角色跨大类混搭
        ├── *.bc7                           # 静态背景（支持 .bc7 与 .png）
        └── dynamic/                        # 按现实系统时间自动切换的分时段动态背景（切换时间统一在 names.json 配置）
            └── <动态背景组ID>/              # 仅需放置时段图片（如 A.bc7 / B.bc7 / C.bc7），无需逐目录放 config.json
                ├── A.bc7
                ├── B.bc7
                └── C.bc7
```

---

## 2. 元数据与中文名称配置规范

### 2.1 统一外置配置文件 `assets/names.json` 与双仓版本号规范

- **主程序与外置 `assets` 版本映射规范**：
  - 主程序版本号采用三段式 `v<主版本>.<次版本>.<修订号>`：前两段 `<主版本>.<次版本>` 对应外置 `assets` 资源包结构版本，最后一段 `<修订号>` 属于程序小改动或错误修复；
  - 外置 `assets` 版本号统一采用 `v<主版本>.<次版本>.x` 形式（如 `v0.10.x`、`v1.0.x`、`v1.2.x`）；
  - 例如：主程序 `v0.10.0`、`v0.10.1`、`v0.10.99` 均无缝使用 `v0.10.x` 的 `assets` 资源包；主程序 `v1.0.0`、`v1.0.11` 均使用 `v1.0.x` 的 `assets` 资源包；跨主/次版本则启动拦截提示，防止资源错配。

全部大类标题、角色分组标题、角色变体名、静态背景名与动态背景名集中配置于 `assets/names.json`：

```json
{
  "version": 2,
  "assets_version": "v0.10.x",
  "dynamic_schedule": {
    "transition_seconds": 1.8,
    "phases": [
      { "image": "A", "start": "06:00" },
      { "image": "B", "start": "16:00" },
      { "image": "C", "start": "18:00" }
    ]
  },
  "categories": {
    "nekopara": {
      "title": "nekopara",
      "character_groups": {
        "chocola": "巧克力",
        "vanilla": "香草"
      },
      "characters": {
        "chocola/maid": "女仆·原版",
        "vanilla/pajama": "睡衣·原版"
      },
      "backgrounds": {
        "BG_24A": "巧克力与香子兰卧室"
      },
      "dynamic_backgrounds": {
        "BG_01": "La Soleil 初版正门"
      }
    },
    "custom": {
      "title": "自制模型",
      "characters": {
        "my_avatar": "看板娘一号"
      }
    }
  }
}
```

- **新增任意大类或角色无需重新编译程序**：在 `categories` 中新增大类条目即可自动在侧边栏渲染折叠分组。
- **静态背景键名同时支持带扩展名与不带扩展名**：如 `"my_room.png"`、`"my_room.bc7"` 与 `"my_room"` 均可自动匹配对应图片。

### 2.2 角色变体 `meta.json`（位于 `characters/<大类>/<分组>/<变体>/meta.json`）

```json
{
  "display_name": "日常便服",
  "cutoff_y": 420.0,
  "order": 10,
  "hidden": false
}
```

- `display_name`（可选）：当 `names.json` 未定义该角色名称时作为备选显示名。
- `cutoff_y`（可选浮点数）：半身立绘底部裁剪基准线坐标，开启“适配屏幕”时用于将角色下沿自然贴合屏幕底部。
- `order`（可选整数，默认 `0`）：同一角色分组内的菜单排列顺序，数值越小越靠前。
- `hidden`（可选布尔值，默认 `false`）：设为 `true` 时在侧边栏菜单中隐藏该变体。

### 2.3 静态与分时段动态背景配置

1. **新增静态背景**：将 `.bc7` 或 `.png` 图片放入 `assets/backgrounds/<大类>/`，在 `assets/names.json` 对应大类的 `"backgrounds"` 中添加 `"文件名": "中文名称"`，重启 `NekoDesktop.exe` 即生效。
2. **统一配置分时段动态背景切换时间**：
   - 动态壁纸的时段切换时间统一提取在根级 `assets/names.json` 的 `"dynamic_schedule"` 字段中（无扩展名 `"image": "A"` 会自动优先匹配目录内的 `A.bc7`，无 `.bc7` 时回退 `A.png`），修改一处即可全局调整所有动态壁纸的早/傍晚/夜间切换时刻与淡入时长。
   - 新增动态背景组时，只需在 `backgrounds/<大类>/dynamic/<组名>/` 下放入全套时段图片（如 `A.bc7`、`B.bc7`、`C.bc7`）并在 `"dynamic_backgrounds"` 中登记中文名，无需再在每个文件夹内重复创建 `config.json`（如有特例仍支持在 `categories.<大类>.dynamic_schedule` 或单目录 `config.json` 局部覆盖）。

---

## 3. 克隆与同步外置 `assets` 仓库

- **在新电脑一键克隆部署外置资源目录**：
  ```powershell
  git clone --depth 1 https://github.com/mitangest/NekoDesktop-Assets.git .\assets
  ```
- **拉取最新资源更新**：
  ```powershell
  cd .\assets
  git pull
  ```

---

## 4. 使用离线工具导入新模型与压缩资源

使用 `win32-portable` 或 `win32-dev` 预设编译时，`build/<preset>/bin/` 下会生成完整的离线资源工具链：

| 工具可执行文件 / 脚本 | 功能说明 |
| :--- | :--- |
| `nekomote_import.exe` | 将 E-mote 编辑器或 `FreeMote` 导出的 `<model.json>` + `<model.resx.json>` 一键打包为 `.nkm` + `.bc7` + `session.nks.json` 并注册进 `assets/names.json` |
| `nekomote_bc7_convert.exe` | 将 RGBA `.png` 角色图集或背景转换为硬件 `BC7`（`NKBC7`）块压缩纹理 |
| `nekomote_audio_convert.exe` | 将原始音频转换为带口型同步包络校验的 `.flac` 压缩音频 |
| `nekomote_png_recompress.exe` | 无损剥离 PNG 元数据并优化滤波重压缩 |
| `nekomote_model_convert.exe` | 在旧版模型格式与当前紧凑二进制 `.nkm` 容器之间无损迁移 |
| `tools/import_all_assets.py` | 批量转换源素材目录并经 Windows `MoveFileExW` 原子发布至目标 `assets/` 目录 |

示例：将导出的自定义 E-mote 模型一键导入外置 `assets` 的 `custom` 大类：

```powershell
.\build\win32-portable\bin\nekomote_import.exe path\to\model.json path\to\model.resx.json `
  --assets .\assets `
  --category custom --category-title "自制模型" `
  --character my_avatar --display-name "看板娘一号"
```
