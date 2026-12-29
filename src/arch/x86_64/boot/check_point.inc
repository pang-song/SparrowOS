; Definition of check_point structure for assembly code
struc check_point
    .success_word:      resd 1      ; u32
    .failure_flags:     resb 1      ; u8
    .failure_caused_excption_num: resb 1  ; u8
    .failure_final_stack_top:     resw 1  ; u16
    .check_point_id:              resw 1  ; u16
    .reserved:                   resw 3  ; u16[3]
endstruc

; Size of check_point structure
%assign check_point_size 16