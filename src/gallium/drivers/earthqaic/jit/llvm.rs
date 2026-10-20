/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: MIT
 */

use llvm_sys::core::{
    LLVMContextCreate, LLVMContextDispose, LLVMCreateBuilderInContext, LLVMDisposeBuilder,
    LLVMDisposeModule,
};
use llvm_sys::prelude::{LLVMBuilderRef, LLVMContextRef, LLVMModuleRef};

use crate::earthqaic_compute::EarthqaicComputeShader;
use crate::earthqaic_ml::EarthqaicMLSubgraph;
use crate::jit::nir::lower_nir;
use crate::jit::subgraph_llvm::lower_subgraph;

pub(super) struct LlvmContext(LLVMContextRef);

impl LlvmContext {
    pub(super) fn new() -> Self {
        Self(unsafe { LLVMContextCreate() })
    }

    pub(super) fn raw(&self) -> LLVMContextRef {
        self.0
    }

    pub(super) fn create_subgraph_module(&self, subgraph: &EarthqaicMLSubgraph) -> LlvmModule<'_> {
        unsafe { LlvmModule::new(self, lower_subgraph(self, subgraph)) }
    }

    pub(super) fn create_nir_module(&self, shader: &EarthqaicComputeShader) -> LlvmModule<'_> {
        unsafe {
            let nir = (*shader).base.ir.nir;
            LlvmModule::new(self, lower_nir(self, nir))
        }
    }
}

impl Drop for LlvmContext {
    fn drop(&mut self) {
        unsafe { LLVMContextDispose(self.0) };
    }
}

pub(super) struct LlvmBuilder<'context> {
    raw: LLVMBuilderRef,
    _context: &'context LlvmContext,
}

impl<'context> LlvmBuilder<'context> {
    pub(super) fn new(context: &'context LlvmContext) -> Self {
        Self {
            raw: unsafe { LLVMCreateBuilderInContext(context.raw()) },
            _context: context,
        }
    }

    pub(super) fn raw(&self) -> LLVMBuilderRef {
        self.raw
    }
}

impl<'context> Drop for LlvmBuilder<'context> {
    fn drop(&mut self) {
        unsafe { LLVMDisposeBuilder(self.raw) };
    }
}

pub(super) struct LlvmModule<'context> {
    raw: LLVMModuleRef,
    _context: &'context LlvmContext,
}

impl<'context> LlvmModule<'context> {
    pub(super) unsafe fn new(context: &'context LlvmContext, raw: LLVMModuleRef) -> Self {
        Self {
            raw,
            _context: context,
        }
    }

    pub(super) fn raw(&self) -> LLVMModuleRef {
        self.raw
    }
}

impl<'context> Drop for LlvmModule<'context> {
    fn drop(&mut self) {
        unsafe { LLVMDisposeModule(self.raw) };
    }
}
