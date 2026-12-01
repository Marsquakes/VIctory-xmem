//! Experimental Windows system-memory backing; deliberately not selected by
//! the existing RADV runtime. A guest address is resolved against its current
//! section, rather than pretending that GPU addresses survive a change of pool.
#![allow(dead_code)]
use std::{ffi::c_void, io, ptr, sync::Arc};
use anyhow::{Result, ensure, anyhow};
use windows::{Win32::{Foundation::HANDLE as WinHandle, Graphics::Direct3D12::*}, core::Interface};
use windows_sys::Win32::{Foundation::{CloseHandle, INVALID_HANDLE_VALUE}, System::{Memory as mem, Threading::GetCurrentProcess}};

mod translation;
const PAGE: usize = 64 << 10;
fn os_error() -> anyhow::Error { io::Error::last_os_error().into() }

struct Section(usize);
impl Drop for Section {
    fn drop(&mut self) {
        unsafe { CloseHandle(self.0 as *mut c_void); }
    }
}
struct View(usize);
impl Drop for View {
    fn drop(&mut self) {
        unsafe { mem::UnmapViewOfFile(mem::MEMORY_MAPPED_VIEW_ADDRESS { Value: self.0 as *mut c_void }); }
    }
}

pub(super) struct Pool {
    // Fields drop in declaration order: release D3D objects before CPU views
    // and finally the section handle. In-flight work must keep the pool alive.
    buffer: ID3D12Resource,
    _heap: ID3D12Heap,
    cpu: View,
    section: Section,
    bytes: usize,
}
impl PartialEq for Pool {
    fn eq(&self, other: &Self) -> bool { std::ptr::eq(self, other) }
}
impl Pool {
    pub(super) fn new(device: &ID3D12Device, bytes: usize) -> Result<Arc<Self>> {
        ensure!(bytes != 0 && bytes % PAGE == 0, "Invalid native pool size");
        let size = bytes as u64;
        let raw = unsafe { mem::CreateFileMappingW(INVALID_HANDLE_VALUE, ptr::null(),
            mem::PAGE_READWRITE | mem::SEC_COMMIT, (size >> 32) as u32,
            size as u32, ptr::null()) };
        if raw.is_null() { return Err(os_error()); }
        let section = Section(raw as usize);
        let view = unsafe { mem::MapViewOfFile(raw, mem::FILE_MAP_ALL_ACCESS, 0, 0, bytes) };
        if view.Value.is_null() { return Err(os_error()); }
        let cpu = View(view.Value as usize);
        let heap: ID3D12Heap = unsafe {
            device.cast::<ID3D12Device3>()?.OpenExistingHeapFromFileMapping(WinHandle(raw))?
        };
        // The existing helper applies the cross-adapter and UAV flags.
        let buffer = crate::inplace::place(device, &heap, 0, size)?;
        Ok(Arc::new(Self { buffer, _heap: heap, cpu, section, bytes }))
    }
    pub(super) fn cpu_address(&self) -> usize { self.cpu.0 }
    pub(super) fn bytes(&self) -> usize { self.bytes }
}

#[derive(Clone)]
pub(super) struct Resolved {
    pub(super) pool: Arc<Pool>,
    pub(super) offset: u64,
}
impl Resolved {
    pub(super) fn resource(&self) -> &ID3D12Resource { &self.pool.buffer }
    pub(super) fn gpu(&self) -> u64 {
        (unsafe { self.pool.buffer.GetGPUVirtualAddress() }) + self.offset
    }
}
struct Binding { pool: Arc<Pool>, offset: usize }

/// An owned one-page placeholder. Mutating mappings requires the caller to
/// synchronize guest threads and GPU work. This is not the existing lazy
/// fault-driven page table; no unsupported mappings are simulated.
pub(super) struct Alias {
    at: usize,
    bound: Option<Binding>,
}
impl Alias {
    pub(super) fn new() -> Result<Self> {
        let at = unsafe { mem::VirtualAlloc2(GetCurrentProcess(), ptr::null(),
            PAGE, mem::MEM_RESERVE | mem::MEM_RESERVE_PLACEHOLDER,
            mem::PAGE_NOACCESS, ptr::null_mut(), 0) };
        if at.is_null() { return Err(os_error()); }
        Ok(Self { at: at as usize, bound: None })
    }
    pub(super) fn address(&self) -> usize { self.at }

    /// # Safety
    /// Caller must stop other CPU accesses to the alias and retire any GPU
    /// work that depends on the guest mapping before changing it.
    pub(super) unsafe fn bind(&mut self, pool: Arc<Pool>, offset: usize) -> Result<()> {
        ensure!(offset % PAGE == 0 && pool.bytes >= PAGE &&
            offset <= pool.bytes - PAGE, "Invalid native alias offset");
        unsafe { self.unbind()?; }
        let mapped = unsafe { mem::MapViewOfFile3(pool.section.0 as *mut c_void,
            GetCurrentProcess(), self.at as *const c_void, offset as u64, PAGE,
            mem::MEM_REPLACE_PLACEHOLDER, mem::PAGE_READWRITE, ptr::null_mut(), 0) };
        if mapped.Value.is_null() { return Err(os_error()); }
        if mapped.Value as usize != self.at {
            unsafe { mem::UnmapViewOfFile(mapped); }
            return Err(anyhow!("Windows returned an unexpected alias address"));
        }
        self.bound = Some(Binding { pool, offset });
        Ok(())
    }
    /// # Safety
    /// Same synchronization requirement as bind.
    pub(super) unsafe fn unbind(&mut self) -> Result<()> {
        if self.bound.is_none() { return Ok(()); }
        let ok = unsafe { mem::UnmapViewOfFile2(GetCurrentProcess(),
            mem::MEMORY_MAPPED_VIEW_ADDRESS { Value: self.at as *mut c_void },
            mem::MEM_PRESERVE_PLACEHOLDER) };
        if ok == 0 { return Err(os_error()); }
        self.bound = None;
        Ok(())
    }
    pub(super) fn resolve(&self, offset: usize, bytes: usize) -> Option<Resolved> {
        if bytes == 0 || offset >= PAGE || bytes > PAGE - offset { return None; }
        let b = self.bound.as_ref()?;
        Some(Resolved { pool: b.pool.clone(), offset: (b.offset + offset) as u64 })
    }
}
impl Drop for Alias {
    fn drop(&mut self) {
        // Ownership of an Alias must end only after all guest/GPU users retire.
        if unsafe { self.unbind() }.is_ok() {
            unsafe { mem::VirtualFree(self.at as *mut c_void, 0, mem::MEM_RELEASE); }
        } else if let Some(binding) = self.bound.take() {
            // Keep the backing alive if Windows refused to unmap a live alias.
            std::mem::forget(binding);
        }
    }
}


/// Resolve a range of title memory into the backing buffers actually mapped
/// there. Each returned span keeps its D3D resource alive. A command must keep
/// these spans alive until its fence completes. Caller is responsible for
/// serializing modifications with submission; this is not the active runtime.
pub(super) struct NativeMappings {
    pages: translation::PageTable<Arc<Pool>>,
}
impl NativeMappings {
    pub(super) fn new() -> Self {
        Self { pages: translation::PageTable::new() }
    }
    pub(super) fn mapped(&mut self, guest: u64, pool: Arc<Pool>, offset: u64, bytes: u64) -> Result<()> {
        ensure!(offset.checked_add(bytes).is_some_and(|end| end <= pool.bytes as u64),
            "Native mapping exceeds backing section");
        self.pages.map(guest, pool, offset, bytes)
    }
    pub(super) fn unmapped(&mut self, guest: u64, bytes: u64) -> Result<()> {
        self.pages.unmap(guest, bytes)
    }
    pub(super) fn resolve(&self, guest: u64, bytes: u64) -> Option<Vec<(Resolved, u64)>> {
        Some(self.pages.resolve(guest, bytes)?.into_iter().map(|span|
            (Resolved { pool: span.pool, offset: span.offset }, span.bytes)
        ).collect())
    }
}


/// Native shader-binding snapshot using the existing renderer's directory
/// ABI. The owner must hold it until the GPU fence completes. This method
/// populates a fresh directory and fresh descriptor run only; overwriting a
/// submitted directory or descriptor run would race in-flight shaders.
pub(super) struct NativeShaderDirectory {
    plan: translation::ShaderDirectory<Arc<Pool>>,
}
impl NativeMappings {
    pub(super) fn shader_directory(&self) -> Result<NativeShaderDirectory> {
        Ok(NativeShaderDirectory {
            plan: self.pages.shader_directory(crate::memory::COPIES,
                |pool| Arc::as_ptr(pool) as usize)?,
        })
    }
}
impl NativeShaderDirectory {
    pub(super) fn slots(&self) -> u32 { self.plan.views.len() as u32 + 1 }
    pub(super) fn write_entries(&self, directory: &mut [[u32; 2]]) -> Result<()> {
        ensure!(directory.len() == victory_shader::emit::MEMORY_PAGES as usize,
            "Incorrect shader directory allocation");
        directory.fill([0, 0]);
        for &(page, entry) in &self.plan.entries { directory[page] = entry; }
        Ok(())
    }
    /// # Safety
    /// The descriptor run starting at base must be freshly allocated for
    /// slots() entries, not used by another GPU submission, and remain owned
    /// until the fence for this snapshot completes.
    pub(super) unsafe fn write_views(
        &self, heap: &crate::descriptor::host::HostHeap, base: u32,
    ) -> Result<()> {
        ensure!(base.checked_add(self.slots() - 1).is_some(), "Descriptor overflow");
        heap.null_raw_uav_at(base);
        for (i, view) in self.plan.views.iter().enumerate() {
            let bytes = ((view.pool.bytes as u64) - view.offset).min(128 << 20);
            heap.raw_uav_at(base + 1 + i as u32, &view.pool.buffer, view.offset, bytes);
        }
        Ok(())
    }
}
