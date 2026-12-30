/* switch/shaders/present.* compiled by uam; the build puts them on the include path. */
    .section .rodata
    .balign 16
    .global wd2_present_vert, wd2_present_vert_end, wd2_present_frag, wd2_present_frag_end
wd2_present_vert:
    .incbin "present_vert.dksh"
wd2_present_vert_end:
    .balign 16
wd2_present_frag:
    .incbin "present_frag.dksh"
wd2_present_frag_end:
