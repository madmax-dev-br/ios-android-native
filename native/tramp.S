// Darwin-ABI entry points that C cannot express.
//
// Darwin arm64 passes every variadic argument on the stack in 8-byte slots; AAPCS64 (Android) passes them in
// registers. Each variadic shim below moves the caller's sp (= the first variadic slot) into the register right after
// the fixed arguments and tail-calls a C function taking (fixed..., const uint64_t *va).
    .text
    .p2align 2

.macro VA_TRAMP name, impl, reg
    .globl \name
    .type \name, %function
\name:
    mov \reg, sp
    b \impl
    .size \name, .-\name
.endm

VA_TRAMP dv_printf,        dsh_printf,        x1
VA_TRAMP dv_fprintf,       dsh_fprintf,       x2
VA_TRAMP dv_sprintf,       dsh_sprintf,       x2
VA_TRAMP dv_snprintf,      dsh_snprintf,      x3
VA_TRAMP dv_asprintf,      dsh_asprintf,      x2
VA_TRAMP dv_dprintf,       dsh_dprintf,       x2
VA_TRAMP dv_sprintf_chk,   dsh_sprintf_chk,   x4
VA_TRAMP dv_snprintf_chk,  dsh_snprintf_chk,  x5
VA_TRAMP dv_scanf,         dsh_scanf,         x1
VA_TRAMP dv_sscanf,        dsh_sscanf,        x2
VA_TRAMP dv_fscanf,        dsh_fscanf,        x2
VA_TRAMP dv_open,          dsh_open,          x2
VA_TRAMP dv_openat,        dsh_openat,        x3
VA_TRAMP dv_fcntl,         dsh_fcntl,         x2
VA_TRAMP dv_ioctl,         s_ioctl_va,        x2
VA_TRAMP dv_syslog,        dsh_syslog,        x2
VA_TRAMP dv_snprintf_l,    dsh_snprintf_l,    x4
VA_TRAMP dv_asprintf_l,    dsh_asprintf_l,    x3

// ___chkstk_darwin: Darwin probes large stack frames page by page (x15 = size). Must preserve every register.
// Linux grows the main stack itself and our guest threads have fully mapped stacks, so nothing to do.
    .globl dsh_chkstk_darwin
    .type dsh_chkstk_darwin, %function
dsh_chkstk_darwin:
    ret

// Thread-local variable thunk (descriptor in x0, returns its address in x0). Darwin code that calls this assumes
// every other register is preserved, so save all caller-saved integer and vector registers around the C part.
    .globl dsh_tlv_thunk
    .type dsh_tlv_thunk, %function
dsh_tlv_thunk:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #(18*8 + 32*16)
    stp x1, x2,   [sp, #0]
    stp x3, x4,   [sp, #16]
    stp x5, x6,   [sp, #32]
    stp x7, x8,   [sp, #48]
    stp x9, x10,  [sp, #64]
    stp x11, x12, [sp, #80]
    stp x13, x14, [sp, #96]
    stp x15, x16, [sp, #112]
    str x17,      [sp, #128]
    add x9, sp, #144
    stp q0, q1,   [x9, #0]
    stp q2, q3,   [x9, #32]
    stp q4, q5,   [x9, #64]
    stp q6, q7,   [x9, #96]
    stp q16, q17, [x9, #128]
    stp q18, q19, [x9, #160]
    stp q20, q21, [x9, #192]
    stp q22, q23, [x9, #224]
    stp q24, q25, [x9, #256]
    stp q26, q27, [x9, #288]
    stp q28, q29, [x9, #320]
    stp q30, q31, [x9, #352]
    bl tlv_get_addr_c
    add x9, sp, #144
    ldp q0, q1,   [x9, #0]
    ldp q2, q3,   [x9, #32]
    ldp q4, q5,   [x9, #64]
    ldp q6, q7,   [x9, #96]
    ldp q16, q17, [x9, #128]
    ldp q18, q19, [x9, #160]
    ldp q20, q21, [x9, #192]
    ldp q22, q23, [x9, #224]
    ldp q24, q25, [x9, #256]
    ldp q26, q27, [x9, #288]
    ldp q28, q29, [x9, #320]
    ldp q30, q31, [x9, #352]
    ldp x1, x2,   [sp, #0]
    ldp x3, x4,   [sp, #16]
    ldp x5, x6,   [sp, #32]
    ldp x7, x8,   [sp, #48]
    ldp x9, x10,  [sp, #64]
    ldp x11, x12, [sp, #80]
    ldp x13, x14, [sp, #96]
    ldp x15, x16, [sp, #112]
    ldr x17,      [sp, #128]
    mov sp, x29
    ldp x29, x30, [sp], #16
    ret

// TSD read: the loader rewrote each `mrs xN, TPIDRRO_EL0` of a runtime image (never of an app) into a branch to an
// island: `sub sp,sp,#160; str x30,[sp]; bl stub; ldr x30,[sp]; ldr xN,[sp,#8]; add sp,sp,#160; b next`, and the stub
// saved x16 at [sp,#16] before jumping here. Every register and the flags are preserved (the site was one `mrs`);
// the Darwin TSD base of this thread is stored at [entry sp + 8]. The 160-byte drop clears Darwin's 128-byte red zone.
    .globl dsh_tsd_common
    .type dsh_tsd_common, %function
dsh_tsd_common:
    sub sp, sp, #560
    stp x0, x1,   [sp, #0]
    stp x2, x3,   [sp, #16]
    stp x4, x5,   [sp, #32]
    stp x6, x7,   [sp, #48]
    stp x8, x9,   [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x17, x18, [sp, #128]
    mrs x9, nzcv
    stp x30, x9,  [sp, #144]
    add x9, sp, #160
    stp q0, q1,   [x9, #0]
    stp q2, q3,   [x9, #32]
    stp q4, q5,   [x9, #64]
    stp q6, q7,   [x9, #96]
    stp q16, q17, [x9, #128]
    stp q18, q19, [x9, #160]
    stp q20, q21, [x9, #192]
    stp q22, q23, [x9, #224]
    stp q24, q25, [x9, #256]
    stp q26, q27, [x9, #288]
    stp q28, q29, [x9, #320]
    stp q30, q31, [x9, #352]
    str x29,      [sp, #544]
    bl darwin_tsd_base
    str x0, [sp, #568]
    add x9, sp, #160
    ldp q0, q1,   [x9, #0]
    ldp q2, q3,   [x9, #32]
    ldp q4, q5,   [x9, #64]
    ldp q6, q7,   [x9, #96]
    ldp q16, q17, [x9, #128]
    ldp q18, q19, [x9, #160]
    ldp q20, q21, [x9, #192]
    ldp q22, q23, [x9, #224]
    ldp q24, q25, [x9, #256]
    ldp q26, q27, [x9, #288]
    ldp q28, q29, [x9, #320]
    ldp q30, q31, [x9, #352]
    ldr x29,      [sp, #544]
    ldp x30, x9,  [sp, #144]
    msr nzcv, x9
    ldp x17, x18, [sp, #128]
    ldp x0, x1,   [sp, #0]
    ldp x2, x3,   [sp, #16]
    ldp x4, x5,   [sp, #32]
    ldp x6, x7,   [sp, #48]
    ldp x8, x9,   [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldr x16,      [sp, #576]
    add sp, sp, #560
    ret
    .size dsh_tsd_common, .-dsh_tsd_common

    .section .note.GNU-stack,"",%progbits

    .text
    .p2align 2
// setjmp / longjmp with Darwin arm64 jmp_buf semantics (int[48], sigjmp_buf int[49]), in the lab's layout:
// x19-x30 at 0, sp at 96, d8-d15 at 112, the saved signal mask at 176, "mask saved" at 184. setjmp and sigsetjmp(b, 1)
// save the thread's mask and longjmp / siglongjmp restore it; _setjmp / _longjmp leave the mask alone, as on Darwin.
.macro JB_SAVE
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
    stp d8, d9, [x0, #112]
    stp d10, d11, [x0, #128]
    stp d12, d13, [x0, #144]
    stp d14, d15, [x0, #160]
.endm

    .globl dsh__setjmp
    .type dsh__setjmp, %function
dsh__setjmp:
    JB_SAVE
    str wzr, [x0, #184]
    mov w0, #0
    ret
    .size dsh__setjmp, .-dsh__setjmp

    .globl dsh_setjmp
    .type dsh_setjmp, %function
dsh_setjmp:
    JB_SAVE
    mov w1, #1
    str w1, [x0, #184]
    add x0, x0, #176
    b dsh_jmp_savemask              // returns 0 to setjmp's caller (x30 is still the caller's)
    .size dsh_setjmp, .-dsh_setjmp

    .globl dsh_sigsetjmp
    .type dsh_sigsetjmp, %function
dsh_sigsetjmp:
    JB_SAVE
    cmp w1, #0
    cset w2, ne
    str w2, [x0, #184]
    cbz w1, 1f
    add x0, x0, #176
    b dsh_jmp_savemask
1:  mov w0, #0
    ret
    .size dsh_sigsetjmp, .-dsh_sigsetjmp

    .globl dsh__longjmp
    .type dsh__longjmp, %function
dsh__longjmp:
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x9, [x0, #96]
    mov sp, x9
    ldp d8, d9, [x0, #112]
    ldp d10, d11, [x0, #128]
    ldp d12, d13, [x0, #144]
    ldp d14, d15, [x0, #160]
    cmp w1, #0
    csinc w0, w1, wzr, ne           // the value, or 1 for 0
    ret
    .size dsh__longjmp, .-dsh__longjmp

    .globl dsh_longjmp
    .type dsh_longjmp, %function
dsh_longjmp:                        // also siglongjmp: the mask comes back when the setjmp saved it
    ldr w2, [x0, #184]
    cbz w2, dsh__longjmp
    stp x0, x1, [sp, #-16]!
    add x0, x0, #176
    bl dsh_jmp_restoremask
    ldp x0, x1, [sp], #16
    b dsh__longjmp
    .size dsh_longjmp, .-dsh_longjmp
