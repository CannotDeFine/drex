// Vitis HLS kernel for the DReX v1 row-slice contract. One AXI bundle lets
// every resident buffer alternate between input and output across products.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ordered kernel ports are the hardware ABI.
extern "C" void drex_matmul(const float *left, const float *right, float *output,
                            unsigned first, unsigned rows, unsigned inner, unsigned columns) {
// Co-simulation supplies the same AXI directives with a test-buffer depth
// in cosim.tcl. Source pragmas would override that depth with a single word.
#if defined(__SYNTHESIS__) && !defined(DREX_RTL_TEST)
#pragma HLS INTERFACE m_axi port = left bundle = data offset = slave
#pragma HLS INTERFACE m_axi port = right bundle = data offset = slave
#pragma HLS INTERFACE m_axi port = output bundle = data offset = slave
#endif
    constexpr unsigned limit = 512;
    constexpr unsigned lanes = 8;
    if (first >= limit || !rows || rows > limit - first || !inner || inner > limit || !columns || columns > limit) {
        return;
    }
    float weights[limit][limit];
    float input[limit];
    float result[limit];
#ifdef __SYNTHESIS__
#pragma HLS ARRAY_PARTITION variable = weights cyclic factor = 8 dim = 2
#pragma HLS ARRAY_PARTITION variable = result cyclic factor = 8 dim = 1
#endif
    for (unsigned k = 0; k < inner; ++k) {
        for (unsigned j = 0; j < columns; ++j) {
#ifdef __SYNTHESIS__
#pragma HLS PIPELINE II = 1
#endif
            weights[k][j] = right[k * columns + j];
        }
    }
    for (unsigned i = first; i < first + rows; ++i) {
        for (unsigned k = 0; k < inner; ++k) {
#ifdef __SYNTHESIS__
#pragma HLS PIPELINE II = 1
#endif
            input[k] = left[i * inner + k];
        }
        for (unsigned k = 0; k < inner; ++k) {
            for (unsigned block = 0; block < columns; block += lanes) {
#ifdef __SYNTHESIS__
#pragma HLS PIPELINE II = 1
#endif
                for (unsigned lane = 0; lane < lanes; ++lane) {
#ifdef __SYNTHESIS__
#pragma HLS UNROLL
#endif
                    const unsigned j = block + lane;
                    if (j < columns) {
                        const float base = k == 0 ? 0.0F : result[j];
                        result[j] = base + input[k] * weights[k][j];
                    }
                }
            }
        }
        for (unsigned j = 0; j < columns; ++j) {
#ifdef __SYNTHESIS__
#pragma HLS PIPELINE II = 1
#endif
            output[i * columns + j] = result[j];
        }
    }
}
