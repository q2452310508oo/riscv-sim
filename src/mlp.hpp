#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include "prog.hpp"
#include "assembler.hpp"
#include "gemm_scalar.hpp"   // 借用 Kernel 與 GEMM_VLEN

// ============================================================
// 兩層 MLP（全連接網路）：
//     H = ReLU( X × W1 + b1 )      第 1 層
//     Y =       H × W2 + b2        第 2 層（最後一層不做 ReLU）
//
// 每一層的核心就是 GEMM（X × W），多做兩件事：
//     + bias（每一行 j 加上 b[j]）
//     ReLU（負數變 0，即 max(x, 0)）
//
// 三個版本（與 GEMM 完全同一套手法，所以結果可以對照）：
//   scalar : 一次算一個元素，用 mul/add/bne
//   vector : 一次算 VL 個元素，用 vle32 / vmacc.vx / vadd.vv / vmax.vx
//   custom : 在 vector 版上，再用 laddi.pi / vlmacc.pi 消除位址計算
//
// 簡化假設：所有矩陣都是 N×N，N 是 VL 的倍數，且 N ≤ 32
//   （記憶體配置每塊 0x1000 bytes = 1024 個 int32）。
// ============================================================
namespace mlp {

constexpr uint32_t X_BASE  = 0x1000;   // 輸入 X（N×N）
constexpr uint32_t W1_BASE = 0x2000;   // 第 1 層權重
constexpr uint32_t B1_BASE = 0x3000;   // 第 1 層 bias（N 個）
constexpr uint32_t H_BASE  = 0x4000;   // 第 1 層輸出（也是第 2 層輸入）
constexpr uint32_t W2_BASE = 0x5000;   // 第 2 層權重
constexpr uint32_t B2_BASE = 0x6000;   // 第 2 層 bias
constexpr uint32_t Y_BASE  = 0x7000;   // 最終輸出

enum class Ver { Scalar, Vector, Custom };

// 產生「一層」：Y = [ReLU]( X × W + b )
//   暫存器：x1=i x2=j x3=k x5=N  x10=X基底 x11=W基底 x12=Y基底 x13=bias基底
inline void layer(Prog& p, Ver ver, uint32_t /*N*/, uint32_t xb, uint32_t wb,
                  uint32_t bb, uint32_t yb, bool relu, const std::string& tag) {
    using namespace asm_;
    const uint32_t VL = GEMM_VLEN / 32;
    auto L = [&](const char* s) { return tag + s; };

    p.emit(u(LUI, 10, xb >> 12), "setup");
    p.emit(u(LUI, 11, wb >> 12), "setup");
    p.emit(u(LUI, 12, yb >> 12), "setup");
    p.emit(u(LUI, 13, bb >> 12), "setup");
    p.emit(addi(1, 0, 0), "setup");                      // i = 0

    p.label(L("i"));
    p.emit(addi(2, 0, 0), "loop");                       // j = 0
    p.label(L("j"));

    if (ver == Ver::Scalar) {
        p.emit(addi(4, 0, 0), "loop");                   // sum = 0
        p.emit(addi(3, 0, 0), "loop");                   // k = 0
        p.label(L("k"));
        // X 位址（x6）與 W 位址（x14）交錯計算，讓雙純量單元可以同時算
        p.emit(mul(6, 1, 5), "addr");
        p.emit(mul(14, 3, 5), "addr");
        p.emit(add(6, 6, 3), "addr");
        p.emit(add(14, 14, 2), "addr");
        p.emit(i(OP_IMM, 0x1, 6, 6, 2), "addr");
        p.emit(i(OP_IMM, 0x1, 14, 14, 2), "addr");
        p.emit(add(6, 6, 10), "addr");
        p.emit(add(14, 14, 11), "addr");
        p.emit(i(LOAD, 0x2, 7, 6, 0), "mem");            // x7 = X[i][k]
        p.emit(i(LOAD, 0x2, 8, 14, 0), "mem");           // x8 = W[k][j]
        p.emit(mul(9, 7, 8), "math");
        p.emit(add(4, 4, 9), "math");
        p.emit(addi(3, 3, 1), "loop");
        p.branch(0x1, 3, 5, L("k"));
        // + bias
        p.emit(i(OP_IMM, 0x1, 6, 2, 2), "addr");         // x6 = j*4
        p.emit(add(6, 6, 13), "addr");                   // + bias 基底
        p.emit(i(LOAD, 0x2, 7, 6, 0), "mem");            // x7 = b[j]
        p.emit(add(4, 4, 7), "math");                    // sum += b[j]
        if (relu) {                                      // if (sum < 0) sum = 0
            p.branch(0x5, 4, 0, L("relu"), "math");      // bge sum, x0 → 跳過
            p.emit(addi(4, 0, 0), "math");
            p.label(L("relu"));
        }
        // 存 Y[i][j]
        p.emit(mul(6, 1, 5), "addr");
        p.emit(add(6, 6, 2), "addr");
        p.emit(i(OP_IMM, 0x1, 6, 6, 2), "addr");
        p.emit(add(6, 6, 12), "addr");
        p.emit(s(STORE, 0x2, 6, 4, 0), "mem");
        p.emit(addi(2, 2, 1), "loop");
    } else {
        p.emit(vsub_vv(3, 3, 3), "math");                // vacc = 0
        if (ver == Ver::Custom) {
            p.emit(mul(20, 1, 5), "addr");               // A 指標 = X + i*N*4
            p.emit(i(OP_IMM, 0x1, 20, 20, 2), "addr");
            p.emit(add(20, 20, 10), "addr");
            p.emit(i(OP_IMM, 0x1, 21, 2, 2), "addr");    // B 指標 = W + j*4
            p.emit(add(21, 21, 11), "addr");
            p.emit(addi(3, 0, 0), "loop");
            p.label(L("k"));
            p.emit(laddi_pi(7, 20), "mem");              // x7 = X[i][k]，x20 += 4
            p.emit(vlmacc_pi(3, 21, 7), "math");         // vacc += x7 × W列，x21 += N*4
            p.emit(addi(3, 3, 1), "loop");
            p.branch(0x1, 3, 5, L("k"));
        } else {
            p.emit(addi(3, 0, 0), "loop");
            p.label(L("k"));
            // X 位址（x6）與 W 位址（x8）交錯計算
            p.emit(mul(6, 1, 5), "addr");
            p.emit(mul(8, 3, 5), "addr");
            p.emit(add(6, 6, 3), "addr");
            p.emit(add(8, 8, 2), "addr");
            p.emit(i(OP_IMM, 0x1, 6, 6, 2), "addr");
            p.emit(i(OP_IMM, 0x1, 8, 8, 2), "addr");
            p.emit(add(6, 6, 10), "addr");
            p.emit(add(8, 8, 11), "addr");
            p.emit(i(LOAD, 0x2, 7, 6, 0), "mem");        // x7 = X[i][k]
            p.emit(vle32(1, 8), "mem");                  // v1 = W[k][j..j+VL-1]
            p.emit(vmacc_vx(3, 7, 1), "math");
            p.emit(addi(3, 3, 1), "loop");
            p.branch(0x1, 3, 5, L("k"));
        }
        // + bias：載入 b[j..j+VL-1]，向量加
        p.emit(i(OP_IMM, 0x1, 6, 2, 2), "addr");         // x6 = j*4
        p.emit(add(6, 6, 13), "addr");
        p.emit(vle32(4, 6), "mem");                      // v4 = b[j..]
        p.emit(vadd_vv(3, 3, 4), "math");                // vacc += bias
        if (relu) p.emit(vmax_vx(3, 3, 0), "math");      // ReLU：max(vacc, 0)
        // 存 Y[i][j..j+VL-1]
        p.emit(mul(6, 1, 5), "addr");
        p.emit(add(6, 6, 2), "addr");
        p.emit(i(OP_IMM, 0x1, 6, 6, 2), "addr");
        p.emit(add(6, 6, 12), "addr");
        p.emit(vse32(3, 6), "mem");
        p.emit(addi(2, 2, (int32_t)VL), "loop");
    }
    p.branch(0x1, 2, 5, L("j"));
    p.emit(addi(1, 1, 1), "loop");
    p.branch(0x1, 1, 5, L("i"));
}

inline gemm::Kernel build(Ver ver, uint32_t N) {
    using namespace asm_;
    Prog p;
    const uint32_t VL = GEMM_VLEN / 32;
    p.emit(addi(5, 0, (int32_t)N), "setup");             // x5 = N
    if (ver != Ver::Scalar) {
        p.emit(addi(9, 0, (int32_t)VL), "setup");
        p.emit(vsetvli(0, 9, VSEW_32 | VLMUL_1), "setup");
    }
    if (ver == Ver::Custom) {
        p.emit(addi(9, 0, (int32_t)(N * 4)), "setup");
        p.emit(setstride(9), "setup");                   // 兩層共用同一個跨距
    }
    layer(p, ver, N, X_BASE, W1_BASE, B1_BASE, H_BASE, true,  "L1_");
    layer(p, ver, N, H_BASE, W2_BASE, B2_BASE, Y_BASE, false, "L2_");
    p.emit(ecall(), "setup");
    gemm::Kernel k;
    k.code  = p.build();
    k.roles = p.roles();
    return k;
}

} // namespace mlp
