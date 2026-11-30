# 畫雙發射比較圖：GEMM（N=32）三個版本 × 三種硬體配置的加速倍率
# 用法：在專案根目錄執行  python3 tools/plot_dual.py build/dual_results.csv
import csv, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib import font_manager

path = sys.argv[1] if len(sys.argv) > 1 else "dual_results.csv"
app  = sys.argv[2] if len(sys.argv) > 2 else "gemm"
N    = sys.argv[3] if len(sys.argv) > 3 else "32"

# 中文字型（找得到就用）
for f in font_manager.findSystemFonts():
    if "NotoSansCJK" in f or "msjh" in f.lower():
        font_manager.fontManager.addfont(f)
        plt.rcParams["font.family"] = font_manager.FontProperties(fname=f).get_name()
        break

rows = {r["version"]: r for r in csv.DictReader(open(path)) if r["app"] == app and r["N"] == N}
base = float(rows["scalar"]["single"])                 # 基準：純量版、單發射
versions = ["scalar", "vector", "custom"]
vnames   = ["純量版", "向量版", "自訂指令版"]
configs  = [("single", "單發射"), ("dual_1s1v", "1 純量 + 1 向量"), ("dual_2s1v", "2 純量 + 1 向量")]
colors   = ["#84b9f3", "#257de0", "#1757ac"]           # 同一色系由淺到深 = 硬體由少到多

fig, ax = plt.subplots(figsize=(8, 4.6), dpi=200)
w = 0.26
for c, (key, label) in enumerate(configs):
    xs = [i + (c - 1) * w for i in range(3)]
    ys = [base / float(rows[v][key]) for v in versions]
    bars = ax.bar(xs, ys, w * 0.92, color=colors[c], label=label, zorder=3)
    for x, y in zip(xs, ys):
        ax.text(x, y + 0.2, f"{y:.1f}×", ha="center", va="bottom", fontsize=8.5, color="#333333")

ax.set_xticks(range(3)); ax.set_xticklabels(vnames, fontsize=11)
ax.set_ylabel("加速倍率（相對純量版單發射）", fontsize=10, color="#555555")
ax.set_title(f"{app.upper()}（N={N}）：自訂指令 vs. 雙發射硬體", fontsize=13, loc="left", pad=12)
ax.grid(axis="y", color="#e5e5e5", zorder=0)
for s in ["top", "right"]: ax.spines[s].set_visible(False)
ax.spines["left"].set_color("#bbbbbb"); ax.spines["bottom"].set_color("#bbbbbb")
ax.tick_params(colors="#555555")
ax.set_ylim(0, max(base / float(rows["custom"]["dual_2s1v"]), 1) * 1.15)
ax.legend(frameon=False, fontsize=9, loc="upper left")
fig.text(0.01, 0.01, "cycle 為簡化模型估計值；依程式順序發射、假設分支預測正確。", fontsize=8, color="#777777")
fig.tight_layout(rect=(0, 0.03, 1, 1))
out = f"fig_dual_{app}.png"
fig.savefig(out); print("已輸出", out)
