#include <cstdint>
#include <vector>
#include <iostream>
#include <iomanip>
#include <cstdlib>
#include <map>
#include <string>
#include <fstream>
#include "memory.hpp"
#include "cpu.hpp"
#include "mlp.hpp"

using Mat = std::vector<int32_t>;

static void put(Memory& mem, uint32_t base, const Mat& m) {
    for (std::size_t i = 0; i < m.size(); ++i)
        mem.store32(base + (uint32_t)i * 4, (uint32_t)m[i]);
}
static Mat get(const Memory& mem, uint32_t base, std::size_t n) {
    Mat out(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = (int32_t)mem.load32(base + (uint32_t)i * 4);
    return out;
}

// C++ 標準答案：Y = [ReLU](X × W + b)
static Mat ref_layer(const Mat& X, const Mat& W, const Mat& b, uint32_t n, bool relu) {
    Mat Y(n * n);
    for (uint32_t i = 0; i < n; ++i)
        for (uint32_t j = 0; j < n; ++j) {
            int32_t sum = 0;
            for (uint32_t k = 0; k < n; ++k) sum += X[i*n+k] * W[k*n+j];
            sum += b[j];
            if (relu && sum < 0) sum = 0;
            Y[i*n+j] = sum;
        }
    return Y;
}

int main(int argc, char** argv) {
    const uint32_t N = (argc > 1) ? (uint32_t)std::atoi(argv[1]) : 8;
    const std::string ver = (argc > 2) ? argv[2] : "scalar";
    if (N > 32 || N % (GEMM_VLEN / 32) != 0) {
        std::cerr << "N 必須是 " << GEMM_VLEN / 32 << " 的倍數且 <= 32\n";
        return 2;
    }

    // 測試資料：小整數、含負數（讓 ReLU 真的有東西可以砍），避免 int32 溢位
    Mat X(N*N), W1(N*N), W2(N*N), b1(N), b2(N);
    for (uint32_t i = 0; i < N; ++i)
        for (uint32_t j = 0; j < N; ++j) {
            X [i*N+j] = (int32_t)((i * 3 + j * 5) % 7) - 3;       // -3 .. 3
            W1[i*N+j] = (int32_t)((i * 5 + j * 3) % 5) - 2;       // -2 .. 2
            W2[i*N+j] = (int32_t)((i * 2 + j * 7) % 5) - 2;
        }
    for (uint32_t j = 0; j < N; ++j) {
        b1[j] = (int32_t)(j % 5) - 2;
        b2[j] = (int32_t)(j % 3) - 1;
    }

    Memory mem(64 * 1024);
    mlp::Ver v = (ver == "custom") ? mlp::Ver::Custom
               : (ver == "vector") ? mlp::Ver::Vector : mlp::Ver::Scalar;
    gemm::Kernel kern = mlp::build(v, N);
    mem.load_program(kern.code, 0);
    put(mem, mlp::X_BASE, X);   put(mem, mlp::W1_BASE, W1); put(mem, mlp::B1_BASE, b1);
    put(mem, mlp::W2_BASE, W2); put(mem, mlp::B2_BASE, b2);

    CPU cpu(mem);
    cpu.run();

    Mat H_ref = ref_layer(X, W1, b1, N, true);
    Mat Y_ref = ref_layer(H_ref, W2, b2, N, false);
    Mat H_sim = get(mem, mlp::H_BASE, N*N);
    Mat Y_sim = get(mem, mlp::Y_BASE, N*N);

    int neg = 0;                       // 統計 ReLU 實際砍掉幾個（證明 ReLU 有作用）
    for (uint32_t i = 0; i < N*N; ++i) {
        int32_t pre = 0;
        for (uint32_t k = 0; k < N; ++k) pre += X[(i/N)*N+k] * W1[k*N+(i%N)];
        pre += b1[i % N];
        if (pre < 0) ++neg;
    }

    bool ok1 = (H_sim == H_ref), ok2 = (Y_sim == Y_ref);
    std::cout << "版本 " << ver << "，N=" << N << "（兩層 MLP：ReLU(X·W1+b1) → ·W2+b2）\n";
    std::cout << "第 1 層輸出 H：" << (ok1 ? "PASS" : "FAIL") << "\n";
    std::cout << "第 2 層輸出 Y：" << (ok2 ? "PASS" : "FAIL") << "\n";
    std::cout << "（第 1 層有 " << neg << " / " << N*N << " 個元素經 ReLU 被歸零）\n";
    std::cout << "最終正確性    ：" << ((ok1 && ok2) ? "PASS（與 C++ 標準答案一致）" : "FAIL") << "\n";

    const auto& s = cpu.stats();
    std::cout << "\n---- 效能 ----\n";
    std::cout << "靜態程式碼長度 : " << kern.code.size() << " 條\n";
    std::cout << "實際執行指令數 : " << s.total  << "\n";
    std::cout << "估計 cycle 數  : " << s.cycles << "\n";

    std::map<std::string, uint64_t> by_role;
    const auto& hits = cpu.pc_hits();
    for (std::size_t i = 0; i < kern.roles.size() && i < hits.size(); ++i)
        by_role[kern.roles[i]] += hits[i];
    auto pct = [&](uint64_t x) { return 100.0 * (double)x / (double)s.total; };
    const char* order[] = {"math", "mem", "addr", "loop", "setup"};
    const char* zh[]    = {"真正的運算  ", "記憶體存取  ", "算記憶體位址", "迴圈控制    ", "初始化      "};
    std::cout << "\n---- 指令用途分布 ----\n" << std::fixed << std::setprecision(1);
    for (int t = 0; t < 5; ++t)
        std::cout << "  " << zh[t] << " : " << std::setw(8) << by_role[order[t]]
                  << "  (" << pct(by_role[order[t]]) << "%)\n";

    {
        bool need_header = !std::ifstream("mlp_results.csv").good();
        std::ofstream csv("mlp_results.csv", std::ios::app);
        if (need_header) csv << "version,N,instret,cycles,math_pct,mem_pct,addr_pct,loop_pct\n";
        csv << ver << "," << N << "," << s.total << "," << s.cycles << ","
            << pct(by_role["math"]) << "," << pct(by_role["mem"]) << ","
            << pct(by_role["addr"]) << "," << pct(by_role["loop"]) << "\n";
        std::cout << "\n（已附加一行到 mlp_results.csv）\n";
    }

    // ---------------- 雙發射計時模型 ----------------
    {
        const auto& ms = cpu.issue_models();
        std::cout << "\n---- 雙發射計時（同一份程式，只改硬體配置）----\n";
        for (const auto& m : ms)
            std::cout << "  " << std::setw(7) << m.name() << " : " << std::setw(9) << m.cycles()
                      << " cycles  (相對單發射 " << std::setprecision(2)
                      << (double)ms[0].cycles() / (double)m.cycles() << "x)\n";
        std::cout << std::setprecision(1);
        if (ms[0].cycles() != s.cycles)
            std::cout << "  [警告] single 模型與原本 cycle 不一致！\n";
        bool hdr = !std::ifstream("dual_results.csv").good();
        std::ofstream dcsv("dual_results.csv", std::ios::app);
        if (hdr) dcsv << "app,version,N,single,dual_1s1v,dual_2s1v\n";
        dcsv << "mlp," << ver << "," << N << "," << ms[0].cycles() << ","
             << ms[1].cycles() << "," << ms[2].cycles() << "\n";
    }
    return (ok1 && ok2) ? 0 : 1;
}
