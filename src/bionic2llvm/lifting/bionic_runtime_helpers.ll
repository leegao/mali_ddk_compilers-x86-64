; Shared Bionic-to-glibc AOT runtime helper definitions.
;
; Compiled once via `bionic2llvm --compile-ir` into `bionic_runtime_helpers.o`
; and linked into every oracle/compiler executable so these helpers are not
; duplicated into every lifted `.ll` module or per-DDK wrapper chunk.

declare ptr @calloc(i64, i64) nounwind
declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)

declare i32 @sched_yield() nounwind

; Thread-safe Itanium C++ ABI guard acquisition.
; Byte 0 states: 0 = uninitialized, 1 = initialized (bit 0 set for AArch64
; fast-path `ldarb; tbnz #0`), 2 = initialization in progress by another thread.
define i64 @__mali_cxa_guard_acquire(i64 %guard_addr) nounwind {
entry:
  %is_null = icmp eq i64 %guard_addr, 0
  br i1 %is_null, label %ret_zero, label %loop
loop:
  %p = inttoptr i64 %guard_addr to ptr
  %v = load atomic i8, ptr %p acquire, align 1
  %done_bit = and i8 %v, 1
  %is_done = icmp ne i8 %done_bit, 0
  br i1 %is_done, label %ret_zero, label %check_uninit
check_uninit:
  %is_uninit = icmp eq i8 %v, 0
  br i1 %is_uninit, label %try_claim, label %spin
try_claim:
  %cx = cmpxchg ptr %p, i8 0, i8 2 acq_rel acquire
  %ok = extractvalue { i8, i1 } %cx, 1
  br i1 %ok, label %ret_one, label %spin
spin:
  %y = call i32 @sched_yield()
  br label %loop
ret_one:
  ret i64 1
ret_zero:
  ret i64 0
}

define void @__mali_cxa_guard_release(i64 %guard_addr) nounwind {
entry:
  %is_null = icmp eq i64 %guard_addr, 0
  br i1 %is_null, label %done, label %write
write:
  %p = inttoptr i64 %guard_addr to ptr
  store atomic i8 1, ptr %p release, align 1
  br label %done
done:
  ret void
}

define void @__mali_cxa_guard_abort(i64 %guard_addr) nounwind {
entry:
  %is_null = icmp eq i64 %guard_addr, 0
  br i1 %is_null, label %done, label %write
write:
  %p = inttoptr i64 %guard_addr to ptr
  store atomic i8 0, ptr %p release, align 1
  br label %done
done:
  ret void
}

define i64 @__mali_next_prime(i64 %n) nounwind {
entry:
  %lt = icmp ult i64 %n, 17
  %cand = select i1 %lt, i64 17, i64 %n
  %or1 = or i64 %cand, 1
  ret i64 %or1
}

define i64 @__mali_sysconf_bionic(i64 %name) nounwind {
entry:
  %is_39 = icmp eq i64 %name, 39
  %is_40 = icmp eq i64 %name, 40
  %is_30 = icmp eq i64 %name, 30
  %is_ps1 = or i1 %is_39, %is_40
  %is_ps = or i1 %is_ps1, %is_30
  %res = select i1 %is_ps, i64 4096, i64 8
  ret i64 %res
}

define i64 @__mali_ahb_stub(i64 %op, i64 %a0, i64 %a1) nounwind {
entry:
  %is_alloc = icmp eq i64 %op, 1
  br i1 %is_alloc, label %do_alloc, label %chk_desc
do_alloc:
  %mem = call ptr @calloc(i64 256, i64 1)
  %mem_i = ptrtoint ptr %mem to i64
  %has_d = icmp ne i64 %a0, 0
  br i1 %has_d, label %copy_d, label %write_nh
copy_d:
  %src_p = inttoptr i64 %a0 to ptr
  call void @llvm.memcpy.p0.p0.i64(ptr %mem, ptr %src_p, i64 40, i1 false)
  br label %write_nh
write_nh:
  %nh_p = getelementptr inbounds i8, ptr %mem, i64 64
  store i32 12, ptr %nh_p, align 4
  %nf_p = getelementptr inbounds i8, ptr %mem, i64 68
  store i32 1, ptr %nf_p, align 4
  %fd_p = getelementptr inbounds i8, ptr %mem, i64 76
  store i32 100, ptr %fd_p, align 4
  %has_out = icmp ne i64 %a1, 0
  br i1 %has_out, label %store_out, label %ret_ok
store_out:
  %out_p = inttoptr i64 %a1 to ptr
  store i64 %mem_i, ptr %out_p, align 8
  br label %ret_ok
chk_desc:
  %is_desc = icmp eq i64 %op, 2
  br i1 %is_desc, label %do_desc, label %chk_nh
do_desc:
  %ok_d1 = icmp ne i64 %a0, 0
  %ok_d2 = icmp ne i64 %a1, 0
  %ok_d = and i1 %ok_d1, %ok_d2
  br i1 %ok_d, label %cp_desc, label %ret_ok
cp_desc:
  %dp0 = inttoptr i64 %a0 to ptr
  %dp1 = inttoptr i64 %a1 to ptr
  call void @llvm.memcpy.p0.p0.i64(ptr %dp1, ptr %dp0, i64 40, i1 false)
  br label %ret_ok
chk_nh:
  %is_nh = icmp eq i64 %op, 3
  br i1 %is_nh, label %do_nh, label %chk_id
do_nh:
  %nh_va = add i64 %a0, 64
  ret i64 %nh_va
chk_id:
  %is_id = icmp eq i64 %op, 4
  %has_id_out = icmp ne i64 %a1, 0
  %do_id_st = and i1 %is_id, %has_id_out
  br i1 %do_id_st, label %st_id, label %ret_ok
st_id:
  %idp = inttoptr i64 %a1 to ptr
  store i64 1095254529, ptr %idp, align 8
  br label %ret_ok
ret_ok:
  ret i64 0
}
