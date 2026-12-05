# OQPSK2 软解调补丁（基于 psk_demod）

适用版本：`fa0f3013`（2026-11-29 上传的最新项目）
补丁文件：`old/oqpsk2_soft.patch`

## 作用

在 `psk_demod` 中新增星座类型：

- `oqpsk2`：已实现的低信噪比软解调路径
- `bpsk2` / `qpsk2`：目前只做类型识别，走原有链路 + 软输出

`oqpsk2` 的主要改动：

1. 半符号偏移改为**分数延迟**，在 Costas 环之前补偿 Q 支路；
   不再强制把采样率重采样到 2 SPS。
2. 载波环支持「宽环捕获 + 窄环跟踪」两段式，便于低 SNR 捕获。
3. 输出 int8 软符号（I/Q 交织），按 SNR 估计的信号幅度归一化，
   直接给软判决 Viterbi / LDPC 使用。
4. 软输出循环保持简单（不使用 MSVC 不支持的 `omp simd`）；SNR 估计去掉每样本 6 次 `sqrt`。
5. CCSDS 的 conv_concat / LDPC / simple_psk 解码器识别 `oqpsk2`
   （`bpsk2`/`qpsk2` 也一并识别），pipeline 不需要改文件。

## Pipeline 用法

```json
"psk_demod": {
  "constellation": "oqpsk2",
  "symbolrate": 1.6e6,
  "rrc_alpha": 0.5,
  "pll_bw": 0.0005
}
```

下游解码器的 `"constellation"` 写 `"oqpsk2"` 或保持 `"oqpsk"` 均可。

## 可选参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `soft_llr` | oqpsk2=true | 按 SNR 归一化软输出 |
| `soft_scale` | 100 | 软符号满量程 |
| `oqpsk_delay_i` | false | 默认延迟 Q 支路；星座转错时改 true |
| `pll_acquire_bw` | max(8*pll_bw, 0.01) | 捕获环带宽 |
| `pll_acquire_samples` | 2 ms 样本数 | 宽环持续样本数 |

## 文件

修改：

- `src-core/modules/demod/module_psk_demod.{h,cpp}`
- `src-core/common/dsp/pll/costas_loop.{h,cpp}`
- `src-core/common/dsp/utils/snr_estimator.cpp`
- `src-core/modules/ccsds/module_ccsds_conv_concat_decoder.cpp`
- `src-core/modules/ccsds/module_ccsds_ldpc_decoder.cpp`
- `src-core/modules/ccsds/module_ccsds_simple_psk_decoder.cpp`

新增：

- `src-core/common/dsp/demod/fractional_delay.{h,cpp}`

## 应用 / 回退

```bash
cd Satdump-1.2.3
git apply old/oqpsk2_soft.patch   # 应用
git apply -R old/oqpsk2_soft.patch # 回退
```

新增了 .cpp 文件，重新构建前需要重新跑一次 CMake，让
`GLOB_RECURSE` 收进去。

## 验证情况

- 已用 clang 对以上文件做语法检查，通过；已去掉 MSVC 不支持的 `#pragma omp simd`。
- 未在真实基带和完整构建上实测 -2 dB 门限；建议先看
  `pll_bw`（0.0003~0.001）和 `oqpsk_delay_i`。
- 若窄环仍锁不住，下一步可加前馈 Viterbi&Viterbi 载波恢复。
