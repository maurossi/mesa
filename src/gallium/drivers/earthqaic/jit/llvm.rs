/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: MIT
 */

use llvm_sys::core::{LLVMContextCreate, LLVMContextDispose};
use llvm_sys::prelude::LLVMContextRef;

pub(super) struct LlvmContext(LLVMContextRef);

impl LlvmContext {
    pub(super) fn new() -> Self {
        Self(unsafe { LLVMContextCreate() })
    }

    pub(super) fn raw(&self) -> LLVMContextRef {
        self.0
    }
}

impl Drop for LlvmContext {
    fn drop(&mut self) {
        unsafe { LLVMContextDispose(self.0) };
    }
}
