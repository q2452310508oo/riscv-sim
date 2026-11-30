#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include <algorithm>
#include "decoder.hpp"

// ============================================================
// 雙發射（dual-issue）計時模型
//
// 【這個檔案只負責「算時間」，不影響任何計算結果】
// 模擬器照常一條一條執行指令、算出正確答案；
// 這裡另外記錄「如果硬體有好幾個執行單元可以同時工作，要花幾個 cycle」。
//
// 想法：
//   原本的模型：所有指令排在同一條線上，cycle = 每條指令的 cycle 相加。
//   雙發射模型：純量單元和向量單元可以「同時」做事，
//               只要兩條指令之間沒有相依（後面的不需要前面的結果）。
//
// 規則（刻意保持簡單）：
//   1. 依程式順序發射（in-order）：後面的指令不能比前面的早開始。
//   2. 每條指令要等到：
//        (a) 它要用的暫存器都已經算好（資料相依）
//        (b) 有一個「適合它的」執行單元有空
//        (c) 記憶體順序：讀取要等之前的寫入完成；寫入要等之前的存取完成
//   3. 每條指令佔用執行單元的時間 = 原本 cycle 模型的數字（mul=3、vmacc=4…）
//   4. 假設分支預測都猜對（不加分支懲罰）
//
// 三種硬體配置（同一次執行同時計算三種）：
//   "single" ：1 個通用單元          → 必須等於原本的 cycle（用來自我驗證）
//   "1S+1V"  ：1 個純量 + 1 個向量單元
//   "2S+1V"  ：2 個純量 + 1 個向量單元（學長建議的配置）
// ============================================================
class IssueModel {
public:
    enum Kind { ANY, SCALAR, VECTOR };

    IssueModel(std::string name, std::vector<Kind> units)
        : name_(std::move(name)), kinds_(std::move(units)), unit_free_(kinds_.size(), 0) {}

    // 一條指令需要知道的資訊
    struct Info {
        Kind kind = SCALAR;          // 該由哪種單元執行
        std::vector<int> reads;      // 要讀的暫存器（編號見 reg_id）
        std::vector<int> writes;     // 要寫的暫存器
        bool mem_load  = false;
        bool mem_store = false;
    };

    // 暫存器編號：x0~x31 → 0~31，v0~v31 → 32~63，
    // 另外兩個「狀態」也當成暫存器處理：vl → 64，stride → 65
    static int X(uint32_t r) { return (int)r; }
    static int V(uint32_t r) { return 32 + (int)r; }
    static constexpr int VL = 64, STRIDE = 65;

    void issue(const Info& in, uint64_t lat) {
        // (1) 依程式順序：不能比上一條早
        uint64_t t = last_issue_;
        // (2) 資料相依：要讀的暫存器要先算好；
        //     要寫的暫存器也等它前一次寫完（避免寫入順序顛倒）
        for (int r : in.reads)  if (r != 0) t = std::max(t, ready_[r]);
        for (int r : in.writes) if (r != 0) t = std::max(t, ready_[r]);
        // (3) 記憶體順序
        if (in.mem_load)  t = std::max(t, last_store_done_);
        if (in.mem_store) t = std::max(t, last_mem_done_);
        // (4) 找一個合適、而且最早有空的執行單元
        int best = -1;
        for (std::size_t u = 0; u < kinds_.size(); ++u) {
            if (kinds_[u] != ANY && kinds_[u] != in.kind) continue;
            if (best < 0 || unit_free_[u] < unit_free_[best]) best = (int)u;
        }
        t = std::max(t, unit_free_[best]);

        uint64_t done = t + lat;
        unit_free_[best] = done;                       // 單元忙到 done
        for (int r : in.writes) if (r != 0) ready_[r] = done;
        if (in.mem_store) last_store_done_ = std::max(last_store_done_, done);
        if (in.mem_load || in.mem_store) last_mem_done_ = std::max(last_mem_done_, done);
        last_issue_ = t;
        finish_ = std::max(finish_, done);
    }

    uint64_t cycles() const { return finish_; }
    const std::string& name() const { return name_; }

private:
    std::string name_;
    std::vector<Kind> kinds_;
    std::vector<uint64_t> unit_free_;
    uint64_t ready_[66] = {};
    uint64_t last_issue_ = 0, last_store_done_ = 0, last_mem_done_ = 0, finish_ = 0;
};

// 把一條解碼後的指令，翻譯成計時模型需要的資訊
inline IssueModel::Info timing_info(const DecodedInst& d) {
    using M = IssueModel;
    M::Info in;
    const uint32_t f3 = d.funct3;
    switch (d.opcode) {
        case 0x13: in.reads = {M::X(d.rs1)}; in.writes = {M::X(d.rd)}; break;           // OP-IMM
        case 0x33: in.reads = {M::X(d.rs1), M::X(d.rs2)}; in.writes = {M::X(d.rd)}; break; // OP / mul
        case 0x03: in.reads = {M::X(d.rs1)}; in.writes = {M::X(d.rd)}; in.mem_load = true; break;
        case 0x23: in.reads = {M::X(d.rs1), M::X(d.rs2)}; in.mem_store = true; break;
        case 0x63: in.reads = {M::X(d.rs1), M::X(d.rs2)}; break;                        // branch
        case 0x6f: in.writes = {M::X(d.rd)}; break;                                      // jal
        case 0x67: in.reads = {M::X(d.rs1)}; in.writes = {M::X(d.rd)}; break;           // jalr
        case 0x37: case 0x17: in.writes = {M::X(d.rd)}; break;                           // lui/auipc
        case 0x73: in.reads = {M::X(d.rs1)}; in.writes = {M::X(d.rd)}; break;           // system
        case 0x57: {                                                                     // RVV
            in.kind = M::VECTOR;
            if (f3 == 0x7) {                       // vsetvli
                in.reads = {M::X(d.rs1)}; in.writes = {M::X(d.rd), M::VL};
            } else if (f3 == 0x6) {                // vle32.v
                in.reads = {M::X(d.rs1), M::VL}; in.writes = {M::V(d.rd)}; in.mem_load = true;
            } else if (f3 == 0x5) {                // vse32.v（來源向量在 rd 欄位）
                in.reads = {M::X(d.rs1), M::V(d.rd), M::VL}; in.mem_store = true;
            } else if (f3 == 0x4) {                // vmacc.vx / vmax.vx
                in.reads = {M::X(d.rs1), M::V(d.rs2), M::V(d.rd), M::VL}; in.writes = {M::V(d.rd)};
            } else {                               // vadd / vsub .vv
                in.reads = {M::V(d.rs1), M::V(d.rs2), M::VL}; in.writes = {M::V(d.rd)};
            }
            break;
        }
        case 0x0b: {                                                                     // 自訂指令
            if (f3 == 0x0) {                       // setstride
                in.reads = {M::X(d.rs1)}; in.writes = {M::STRIDE};
            } else if (f3 == 0x1) {                // vlmacc.pi：向量工作 → 向量單元
                in.kind = M::VECTOR;
                in.reads  = {M::X(d.rs1), M::X(d.rs2), M::V(d.rd), M::STRIDE, M::VL};
                in.writes = {M::V(d.rd), M::X(d.rs1)};
                in.mem_load = true;
            } else if (f3 == 0x2) {                // laddi.pi：純量工作 → 純量單元
                in.reads  = {M::X(d.rs1)};
                in.writes = {M::X(d.rd), M::X(d.rs1)};
                in.mem_load = true;
            }
            break;
        }
        default: break;
    }
    return in;
}
