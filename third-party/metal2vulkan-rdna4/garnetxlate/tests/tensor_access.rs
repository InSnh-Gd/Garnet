use serde_json::Value;
use std::process::Command;

const STRIDED: &str = r#"
define void @read_slice(ptr addrspace(1) %tensor, ptr addrspace(1) %out, i32 %index) {
entry:
  %coords = alloca [2 x i32], align 4
  %x = getelementptr [2 x i32], ptr %coords, i64 0, i64 0
  %y = getelementptr [2 x i32], ptr %coords, i64 0, i64 1
  store i32 %index, ptr %x, align 4
  store i32 1, ptr %y, align 4
  %element = call ptr addrspace(1) @air.get_data_pointer_typed_global_tensor.s.i32.global(ptr addrspace(1) %tensor, i16 2, ptr %coords, i8 1)
  %value = load float, ptr addrspace(1) %element, align 4
  %dst = getelementptr float, ptr addrspace(1) %out, i32 %index
  store float %value, ptr addrspace(1) %dst, align 4
  ret void
}
declare ptr addrspace(1) @air.get_data_pointer_typed_global_tensor.s.i32.global(ptr addrspace(1), i16, ptr, i8)
!air.kernel = !{!0}
!0 = !{ptr @read_slice, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.tensor", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"tensor<float, dextents<int, 2>>"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float"}
!5 = !{i32 2, !"air.thread_position_in_grid"}
"#;

#[test]
fn strided_tensor_reads_use_the_buffer_registry() {
    let (spv, metadata) = garnetxlate::translate_text(STRIDED, [16, 1, 1]).unwrap();
    let metadata: Value = serde_json::from_slice(&metadata).unwrap();
    assert_eq!(metadata["buffer_address_table_version"], 3);
    assert_eq!(metadata["bindings"][0]["declared_size"], 272);
    assert_eq!(metadata["bindings"][0]["type_name"], "garnet_tensor_descriptor_v1");
    let path = std::env::temp_dir().join(format!("garnet-tensor-access-{}.spv", std::process::id()));
    std::fs::write(&path, spv).unwrap();
    let validation = Command::new("spirv-val").args(["--target-env", "vulkan1.4"]).arg(&path).output();
    std::fs::remove_file(path).unwrap();
    let validation = validation.unwrap();
    assert!(validation.status.success(), "{}", String::from_utf8_lossy(&validation.stderr));
}

#[test]
fn tensor_reads_reject_ordinary_buffer_descriptors_and_escaping_pointers() {
    let untrusted = STRIDED.replace("(ptr addrspace(1) %tensor, i16 2", "(ptr addrspace(1) %out, i16 2");
    assert!(garnetxlate::translate_text(&untrusted, [16, 1, 1]).is_err());
    let escape = STRIDED.replace("  %value =", "  %derived = ptrtoint ptr addrspace(1) %element to i64\n  %value =");
    assert!(garnetxlate::translate_text(&escape, [16, 1, 1]).is_err());
}
