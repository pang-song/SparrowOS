; 按照头文件定义的check_point结构体格式
struc check_point
    .success_word:        resd 1   ; u32 success_word
    .failure_flags:       resb 1   ; u8 failure_flags
    .failure_caused_excption_num: resb 1   ; u8 failure_caused_excption_num
    .failure_final_stack_top:     resw 1   ; u16 failure_final_stack_top
    .check_point_id:      resw 1   ; u16 check_point_id
    .reserved:            resw 3   ; u16 reserved[3]
endstruc