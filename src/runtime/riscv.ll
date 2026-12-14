declare float @llvm.sqrt.f32(float)

define weak_odr float @fast_inverse_f32(float %x) nounwind alwaysinline {
  %y = fdiv float 1.0, %x
  ret float %y
}

define weak_odr float @fast_inverse_sqrt_f32(float %x) nounwind alwaysinline {
  %y = call float @llvm.sqrt.f32(float %x)
  %z = fdiv float 1.0, %y
  ret float %z
}
