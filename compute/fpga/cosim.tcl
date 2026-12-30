# Run in a separate build directory with Vitis HLS 2022.2. No board access.
set here [file dirname [file normalize [info script]]]
open_project drex_u55c_rtl
set_top drex_matmul
add_files [file join $here drex_matmul.cpp] -cflags "-DDREX_RTL_TEST"
add_files -tb [file join $here .. .. tests u55c_kernel_test.cc] -cflags "-DDREX_RTL_TEST -std=c++14"
open_solution rtl -flow_target vitis
set_part xcu55c-fsvh2892-2L-e
create_clock -period 5
# The depth bounds are only needed by the co-simulation AXI adapter.
foreach name {left right output} {
    set_directive_interface -mode m_axi -depth 4096 -bundle data -offset slave drex_matmul $name
}
csim_design
csynth_design
cosim_design -rtl verilog -tool xsim -trace_level none
exit
