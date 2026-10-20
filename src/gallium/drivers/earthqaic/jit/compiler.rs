/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: MIT
 */

use std::ffi::{c_char, CStr, CString};
use std::fs;
use std::os::unix::io::FromRawFd;
use std::process::Command;
use std::ptr;

extern crate llvm_sys;
use llvm_sys::analysis::{LLVMVerifierFailureAction, LLVMVerifyModule};
use llvm_sys::core::*;
use llvm_sys::prelude::*;
use llvm_sys::target::*;
use llvm_sys::target_machine::LLVMCodeGenFileType;
use llvm_sys::target_machine::*;

use crate::driver_dir;
use crate::earthqaic_compute::EarthqaicComputeShader;
use crate::earthqaic_ml::EarthqaicMLSubgraph;
use crate::jit::error::JitError;
use crate::jit::nir::*;
use crate::jit::subgraph_llvm::*;

pub fn link_to_so(objs: &[&str], shared: &str) -> Result<(), JitError> {
    let mut cmd = Command::new("clang");

    cmd.arg("--target=hexagon-unknown-elf")
        .arg("-fuse-ld=lld")
        .arg("-Wl,-z,separate-loadable-segments")
        .arg("-Wl,--verbose")
        .arg("-ffreestanding")
        .arg("-fno-builtin")
        .arg("-nostdlib")
        .arg("-std=c++17")
        .arg("-mv68")
        .arg("-mhvx=v68")
        .arg("-mhvx-ieee-fp")
        .arg("-fPIC")
        .arg("-shared")
        .arg("-o")
        .arg(shared);

    // Add all object files
    cmd.args(objs);

    let output = cmd
        .output()
        .map_err(|e| JitError::CompileError(format!("Failed to run linker for {shared}: {e}")))?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        eqaic_eprintln!("Failed to link {shared}: {stderr}");
        return Err(JitError::CompileError(format!(
            "Failed to link {shared}: {stderr}"
        )));
    } else {
        eqaic_debugln!(
            "{} link output:\n{}",
            shared,
            String::from_utf8_lossy(&output.stderr)
        );
    }
    Ok(())
}

unsafe fn llvm_error_message(error: *mut c_char, fallback: &str) -> String {
    if error.is_null() {
        return fallback.to_string();
    }

    let message = unsafe { CStr::from_ptr(error) }
        .to_string_lossy()
        .into_owned();
    unsafe { LLVMDisposeMessage(error) };
    message
}

unsafe fn build_llvm_for_hexagon(module: LLVMModuleRef, obj_file: &str) -> Result<(), JitError> {
    LLVMInitializeHexagonTarget();
    LLVMInitializeHexagonTargetInfo();
    LLVMInitializeHexagonTargetMC();
    LLVMInitializeHexagonAsmPrinter();

    let mut error = std::ptr::null_mut();

    let triple = CString::new("hexagon")
        .map_err(|e| JitError::CompileError(format!("Invalid LLVM target triple: {e}")))?;
    LLVMSetTarget(module, triple.as_ptr());

    // Create target machine
    let mut target = ptr::null_mut();
    if LLVMGetTargetFromTriple(triple.as_ptr(), &mut target, &mut error) != 0 {
        return Err(JitError::CompileError(unsafe {
            llvm_error_message(error, "Failed to get Hexagon LLVM target")
        }));
    }

    let isa = CString::new("hexagonv68")
        .map_err(|e| JitError::CompileError(format!("Invalid LLVM ISA: {e}")))?;
    let features = CString::new("+hvxv68,+hvx-ieee-fp")
        .map_err(|e| JitError::CompileError(format!("Invalid LLVM feature set: {e}")))?;
    let target_machine = LLVMCreateTargetMachine(
        target,
        triple.as_ptr(),
        isa.as_ptr(),
        features.as_ptr(),
        LLVMCodeGenOptLevel::LLVMCodeGenLevelDefault,
        LLVMRelocMode::LLVMRelocPIC,
        LLVMCodeModel::LLVMCodeModelDefault,
    );
    if target_machine.is_null() {
        return Err(JitError::CompileError(
            "Failed to create Hexagon LLVM target machine".to_string(),
        ));
    }

    // Emit assembly
    let output_file = CString::new(obj_file)
        .map_err(|e| JitError::CompileError(format!("Invalid object path: {e}")))?;
    if LLVMTargetMachineEmitToFile(
        target_machine,
        module,
        output_file.as_ptr() as *mut _,
        LLVMCodeGenFileType::LLVMObjectFile,
        &mut error,
    ) != 0
    {
        let message = llvm_error_message(error, "Failed to emit EarthQAIC object");
        LLVMDisposeTargetMachine(target_machine);
        return Err(JitError::CompileError(message));
    }

    LLVMDisposeTargetMachine(target_machine);
    Ok(())
}

struct TempFile {
    _file: fs::File,
    path: String,
}

impl Drop for TempFile {
    fn drop(&mut self) {
        if let Err(e) = fs::remove_file(&self.path) {
            if e.kind() != std::io::ErrorKind::NotFound {
                eqaic_eprintln!("Error removing temporary file {}: {}", self.path, e);
            }
        }
    }
}

/*
 * Create a uniquely-named temporary file with the given suffix (e.g.
 * ".o") in the system temp dir. The open file keeps the fd reservation
 * alive until the caller is done with the path, and Drop removes the file.
 */
fn make_temp_file(suffix: &str) -> Result<TempFile, JitError> {
    let template = format!(
        "{}/earthqaicXXXXXX{}",
        std::env::temp_dir().display(),
        suffix
    );
    let mut template_bytes = CString::new(template)
        .map_err(|e| {
            JitError::CompileError(format!("Temporary file template contains a NUL byte: {e}"))
        })?
        .into_bytes_with_nul();

    let fd = unsafe {
        libc::mkstemps(
            template_bytes.as_mut_ptr() as *mut libc::c_char,
            suffix.len() as libc::c_int,
        )
    };
    if fd < 0 {
        return Err(JitError::CompileError(
            "Failed to create temporary file.".to_string(),
        ));
    }

    template_bytes.pop(); // drop the trailing NUL
                          // `template_bytes` originated from a Rust `String`; removing the NUL added
                          // by `CString` restores that valid UTF-8 string.
    let path = unsafe { String::from_utf8_unchecked(template_bytes) };
    let file = unsafe { fs::File::from_raw_fd(fd) };
    Ok(TempFile { _file: file, path })
}

/*
 * Verify an already-lowered LLVM module, emit it to a hexagon object
 * file, link it (with any extra_objs) into a shared object, and read
 * the resulting bytes back. Shared by compile_subgraph/compile_nir,
 * which differ only in how they produce `module`/`context` and in
 * extra_objs (compile_subgraph links against operators.o; compile_nir
 * doesn't).
 *
 * Also returns the linked file's basename, which callers use to tag
 * the operator when executing it on device -- it's already unique
 * (mkstemps guarantees that) and short enough to fit the qshim's
 * fixed-size exeName buffer, unlike the full temp path.
 */
unsafe fn build_and_link(
    context: LLVMContextRef,
    module: LLVMModuleRef,
    extra_objs: &[String],
) -> Result<(Vec<u8>, String), JitError> {
    let mut verify_error = ptr::null_mut();
    let verify = LLVMVerifyModule(
        module,
        LLVMVerifierFailureAction::LLVMReturnStatusAction,
        &mut verify_error,
    );
    if verify != 0 {
        let message = llvm_error_message(verify_error, "LLVM verification failed");
        LLVMDisposeModule(module);
        LLVMContextDispose(context);
        return Err(JitError::CompileError(message));
    }

    let o_file = match make_temp_file(".o") {
        Ok(file) => file,
        Err(e) => {
            LLVMDisposeModule(module);
            LLVMContextDispose(context);
            return Err(e);
        }
    };
    let emit_result = build_llvm_for_hexagon(module, &o_file.path);

    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    emit_result?;

    let so_file = make_temp_file(".so")?;
    let exe_name = std::path::Path::new(&so_file.path)
        .file_name()
        .ok_or_else(|| JitError::CompileError("Missing temporary output filename".to_string()))?
        .to_string_lossy()
        .into_owned();

    let mut objs: Vec<&str> = vec![&o_file.path];
    objs.extend(extra_objs.iter().map(|s| s.as_str()));
    link_to_so(&objs, &so_file.path)?;

    let so_bytes = std::fs::read(&so_file.path).map_err(|e| {
        JitError::CompileError(format!(
            "Failed to read linked operator {}: {e}",
            so_file.path
        ))
    })?;

    Ok((so_bytes, exe_name))
}

pub fn compile_subgraph(subgraph: &EarthqaicMLSubgraph) -> Result<(Vec<u8>, String), JitError> {
    let tfl_ops_file = format!("{}/tensor_ops.o", driver_dir());
    let hexagon_lib_file = format!("{}/libhexagon.a", driver_dir());
    unsafe {
        let context = LLVMContextCreate();
        let module = lower_subgraph(context, subgraph);
        build_and_link(context, module, &[tfl_ops_file, hexagon_lib_file])
    }
}

pub fn compile_nir(shader: &EarthqaicComputeShader) -> Result<(Vec<u8>, String), JitError> {
    let nir = unsafe { (*shader).base.ir.nir };
    unsafe {
        let context = LLVMContextCreate();
        let module = lower_nir(context, nir);
        build_and_link(context, module, &[])
    }
}
