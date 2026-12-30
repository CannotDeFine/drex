# Run with XRT and Vitis initialized. The default target only builds an
# application image. It never programs a card or writes on-board flash.
VPP ?= v++
HLS ?= vitis_hls
PLATFORM ?= xilinx_u55c_gen3x16_xdma_3_202210_1
KERNEL := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))drex_matmul.cpp
FLAGS := -t hw --platform $(PLATFORM) --kernel_frequency 200
.PHONY: image cosim
image: drex_matmul.xclbin

cosim:
	$(HLS) -f $(dir $(KERNEL))cosim.tcl

drex_matmul.xo: $(KERNEL)
	$(VPP) $(FLAGS) -c -k drex_matmul --temp_dir compile -o $@ $<

drex_matmul.xclbin: drex_matmul.xo
	$(VPP) $(FLAGS) -l --temp_dir link --vivado.synth.jobs 4 --vivado.impl.jobs 4 \
	    --connectivity.sp drex_matmul_1.left:HBM[0] \
	    --connectivity.sp drex_matmul_1.right:HBM[0] \
	    --connectivity.sp drex_matmul_1.output:HBM[0] -o $@ $<
