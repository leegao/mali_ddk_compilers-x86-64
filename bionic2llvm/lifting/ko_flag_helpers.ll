; Shared AArch64 NZCV flag computation helpers for lifted kernel modules (.ko).
;
; Included/linked into lifted kernel module IR so every `lifted_*` function
; lowers flag updates through LLVM's `alwaysinline` + `default<O2>` pipeline
; while preserving exact `struct LiftedKbaseCPU` byte offsets:
;   n = 784, z = 785, c = 786, v = 787 (1 byte each).

define internal i32 @lifted_sub32_flags(ptr nocapture noundef nonnull %c, i32 %a, i32 %b) alwaysinline nounwind {
entry:
  %r = sub i32 %a, %b
  %n_b = icmp slt i32 %r, 0
  %z_b = icmp eq i32 %r, 0
  %c_b = icmp uge i32 %a, %b
  %x1 = xor i32 %a, %b
  %x2 = xor i32 %a, %r
  %va = and i32 %x1, %x2
  %v_b = icmp slt i32 %va, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %c_u = zext i1 %c_b to i8
  %v_u = zext i1 %v_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 %c_u, ptr %pc, align 1
  store i8 %v_u, ptr %pv, align 1
  ret i32 %r
}

define internal i64 @lifted_sub64_flags(ptr nocapture noundef nonnull %c, i64 %a, i64 %b) alwaysinline nounwind {
entry:
  %r = sub i64 %a, %b
  %n_b = icmp slt i64 %r, 0
  %z_b = icmp eq i64 %r, 0
  %c_b = icmp uge i64 %a, %b
  %x1 = xor i64 %a, %b
  %x2 = xor i64 %a, %r
  %va = and i64 %x1, %x2
  %v_b = icmp slt i64 %va, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %c_u = zext i1 %c_b to i8
  %v_u = zext i1 %v_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 %c_u, ptr %pc, align 1
  store i8 %v_u, ptr %pv, align 1
  ret i64 %r
}

define internal i32 @lifted_add32_flags(ptr nocapture noundef nonnull %c, i32 %a, i32 %b) alwaysinline nounwind {
entry:
  %r = add i32 %a, %b
  %n_b = icmp slt i32 %r, 0
  %z_b = icmp eq i32 %r, 0
  %c_b = icmp ult i32 %r, %a
  %x1 = xor i32 %a, %r
  %x2 = xor i32 %b, %r
  %va = and i32 %x1, %x2
  %v_b = icmp slt i32 %va, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %c_u = zext i1 %c_b to i8
  %v_u = zext i1 %v_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 %c_u, ptr %pc, align 1
  store i8 %v_u, ptr %pv, align 1
  ret i32 %r
}

define internal i64 @lifted_add64_flags(ptr nocapture noundef nonnull %c, i64 %a, i64 %b) alwaysinline nounwind {
entry:
  %r = add i64 %a, %b
  %n_b = icmp slt i64 %r, 0
  %z_b = icmp eq i64 %r, 0
  %c_b = icmp ult i64 %r, %a
  %x1 = xor i64 %a, %r
  %x2 = xor i64 %b, %r
  %va = and i64 %x1, %x2
  %v_b = icmp slt i64 %va, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %c_u = zext i1 %c_b to i8
  %v_u = zext i1 %v_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 %c_u, ptr %pc, align 1
  store i8 %v_u, ptr %pv, align 1
  ret i64 %r
}

define internal i32 @lifted_and32_flags(ptr nocapture noundef nonnull %c, i32 %a, i32 %b) alwaysinline nounwind {
entry:
  %r = and i32 %a, %b
  %n_b = icmp slt i32 %r, 0
  %z_b = icmp eq i32 %r, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 0, ptr %pc, align 1
  store i8 0, ptr %pv, align 1
  ret i32 %r
}

define internal i64 @lifted_and64_flags(ptr nocapture noundef nonnull %c, i64 %a, i64 %b) alwaysinline nounwind {
entry:
  %r = and i64 %a, %b
  %n_b = icmp slt i64 %r, 0
  %z_b = icmp eq i64 %r, 0
  %n_u = zext i1 %n_b to i8
  %z_u = zext i1 %z_b to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 0, ptr %pc, align 1
  store i8 0, ptr %pv, align 1
  ret i64 %r
}

define internal void @lifted_set_nzcv_imm(ptr nocapture noundef nonnull %c, i32 %imm4) alwaysinline nounwind {
entry:
  %n_sh = lshr i32 %imm4, 3
  %z_sh = lshr i32 %imm4, 2
  %c_sh = lshr i32 %imm4, 1
  %n_m = and i32 %n_sh, 1
  %z_m = and i32 %z_sh, 1
  %c_m = and i32 %c_sh, 1
  %v_m = and i32 %imm4, 1
  %n_u = trunc i32 %n_m to i8
  %z_u = trunc i32 %z_m to i8
  %c_u = trunc i32 %c_m to i8
  %v_u = trunc i32 %v_m to i8
  %pn = getelementptr inbounds i8, ptr %c, i64 784
  %pz = getelementptr inbounds i8, ptr %c, i64 785
  %pc = getelementptr inbounds i8, ptr %c, i64 786
  %pv = getelementptr inbounds i8, ptr %c, i64 787
  store i8 %n_u, ptr %pn, align 1
  store i8 %z_u, ptr %pz, align 1
  store i8 %c_u, ptr %pc, align 1
  store i8 %v_u, ptr %pv, align 1
  ret void
}

define internal void @lifted_ccmp64_flags(ptr nocapture noundef nonnull %c, i1 %cond, i64 %a, i64 %b, i32 %imm4) alwaysinline nounwind {
entry:
  br i1 %cond, label %do_cmp, label %do_imm
do_cmp:
  %dummy = call i64 @lifted_sub64_flags(ptr %c, i64 %a, i64 %b)
  ret void
do_imm:
  call void @lifted_set_nzcv_imm(ptr %c, i32 %imm4)
  ret void
}

define internal void @lifted_ccmp32_flags(ptr nocapture noundef nonnull %c, i1 %cond, i32 %a, i32 %b, i32 %imm4) alwaysinline nounwind {
entry:
  br i1 %cond, label %do_cmp, label %do_imm
do_cmp:
  %dummy = call i32 @lifted_sub32_flags(ptr %c, i32 %a, i32 %b)
  ret void
do_imm:
  call void @lifted_set_nzcv_imm(ptr %c, i32 %imm4)
  ret void
}
