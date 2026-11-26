use std::collections::BTreeMap;
use std::ffi::c_char;
use std::ffi::c_void;
use std::ffi::CStr;
use std::ffi::CString;
use std::ptr::null_mut;
use std::sync::atomic::AtomicPtr;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::sync::Mutex;

use magma_gpu::util::FromRawDescriptor;
use magma_gpu::util::Handle as MagmaGpuHandle;
use magma_gpu::util::IntoRawDescriptor;
use magma_gpu::util::MappedRegion;
use magma_gpu::util::OwnedDescriptor;
use magma_gpu::util::RawDescriptor;
use magma_gpu::util::RawMapping;
use zerocopy::IntoBytes;
use zerocopy::TryFromBytes;

use crate::defines::buffer_flags_get_map_info;
use crate::defines::MagmaAddressSpaceProperties;
use crate::defines::MagmaCreateBufferInfo;
use crate::defines::MagmaCreateQueueInfo;
use crate::defines::MagmaCreateSemaphoreInfo;
use crate::defines::MagmaImportHandleInfo;
use crate::defines::MagmaMappedMemoryRange;
use crate::defines::MagmaPhysicalDeviceInfo;
use crate::defines::MagmaPollCondition;
use crate::defines::MagmaPollItem;
use crate::defines::MagmaPollType;
use crate::defines::MagmaQueueFamilyProperties;
use crate::defines::MagmaQueueFlags;
use crate::defines::MagmaQueuePriority;
use crate::defines::MagmaSubmitInfo;
use crate::defines::MagmaSubmitPayload;
use crate::defines::MagmaSyncCapability;
use crate::defines::MagmaSyncProperties;
use crate::defines::MagmaSyncType;
use crate::defines::MagmaTimestampProperties;
use crate::defines::MAGMA_BUS_TYPE_PCI;
use crate::defines::MAGMA_MAX_PHYSICAL_DEVICES;
use crate::device::PhysicalDevice;
use crate::error::Error;
use crate::error::Result;
use crate::protocol::MagmaGpuMapFlags;
use crate::protocol::MagmaHandleType;
use crate::protocol::MagmaSemaphoreUseFlags;
use crate::traits::AsVirtGpu;
use crate::traits::AsVirtioSemaphore;
use crate::traits::BackendAddressSpace;
use crate::traits::BackendBuffer;
use crate::traits::BackendDevice;
use crate::traits::BackendPhysicalDevice;
use crate::traits::BackendQueue;
use crate::traits::BackendSemaphore;
use crate::traits::GenericAddressSpace;
use crate::traits::GenericBuffer;
use crate::traits::GenericDevice;
use crate::traits::GenericPhysicalDevice;
use crate::traits::GenericQueue;
use crate::traits::GenericSemaphore;
use crate::traits::MagmaVendorQueryResult;
use crate::vendor::intel::MagmaIntelDeviceInfo;
use crate::vendor::intel::MAGMA_INTEL_QUERY_DEVICE_INFO;

#[allow(non_camel_case_types)]
pub type zx_handle_t = u32;
#[allow(non_camel_case_types)]
pub type zx_status_t = i32;
#[allow(non_camel_case_types)]
pub type zx_time_t = i64;
#[allow(non_camel_case_types)]
pub type zx_duration_t = i64;
#[allow(non_camel_case_types)]
pub type zx_signals_t = u32;

pub const ZX_HANDLE_INVALID: zx_handle_t = 0;
pub const ZX_OK: zx_status_t = 0;
pub const ZX_ERR_INTERNAL: zx_status_t = -1;
pub const ZX_ERR_NOT_SUPPORTED: zx_status_t = -2;
pub const ZX_ERR_NO_RESOURCES: zx_status_t = -3;
pub const ZX_ERR_NO_MEMORY: zx_status_t = -4;
pub const ZX_ERR_INVALID_ARGS: zx_status_t = -10;
pub const ZX_ERR_BAD_HANDLE: zx_status_t = -11;
pub const ZX_ERR_WRONG_TYPE: zx_status_t = -12;
pub const ZX_ERR_BAD_STATE: zx_status_t = -20;
pub const ZX_ERR_TIMED_OUT: zx_status_t = -21;
pub const ZX_ERR_SHOULD_WAIT: zx_status_t = -22;
pub const ZX_ERR_CANCELED: zx_status_t = -23;
pub const ZX_ERR_PEER_CLOSED: zx_status_t = -24;
pub const ZX_ERR_ACCESS_DENIED: zx_status_t = -30;
pub const ZX_ERR_IO: zx_status_t = -40;

pub const ZX_CHANNEL_READABLE: zx_signals_t = 1 << 0;
pub const ZX_CHANNEL_PEER_CLOSED: zx_signals_t = 1 << 2;
pub const ZX_EVENT_SIGNALED: zx_signals_t = 1 << 3;

pub const MAGMA_QUERY_VENDOR_ID: u64 = 0;
pub const MAGMA_QUERY_DEVICE_ID: u64 = 1;
pub const MAGMA_QUERY_MAXIMUM_INFLIGHT_PARAMS: u64 = 5;
pub const MAGMA_QUERY_VENDOR_PARAM_0: u64 = 10000;
pub const MAGMA_INTEL_GEN_QUERY_GTT_SIZE: u64 = MAGMA_QUERY_VENDOR_PARAM_0 + 1;
pub const MAGMA_INTEL_GEN_QUERY_TOPOLOGY: u64 = MAGMA_QUERY_VENDOR_PARAM_0 + 4;
pub const MAGMA_INTEL_GEN_QUERY_TIMESTAMP_FREQUENCY: u64 = MAGMA_QUERY_VENDOR_PARAM_0 + 6;

const MAGMA_FIDL_MAP_FLAG_READ: u64 = 0x1;
const MAGMA_FIDL_MAP_FLAG_WRITE: u64 = 0x2;
const MAGMA_FIDL_MAP_FLAG_EXECUTE: u64 = 0x4;
const MAGMA_FIDL_MAP_FLAG_GROWABLE: u64 = 0x8;

const MAGMA_FIDL_OBJECT_TYPE_BUFFER: u32 = 11;
const MAGMA_FIDL_OBJECT_TYPE_SEMAPHORE: u32 = 12;
const MAGMA_FIDL_IMPORT_FLAG_SEMAPHORE_ONE_SHOT: u64 = 0x1;

const MAGMA_FIDL_PRIORITY_LOW: u64 = 128;
const MAGMA_FIDL_PRIORITY_MEDIUM: u64 = 256;
const MAGMA_FIDL_PRIORITY_HIGH: u64 = 512;
const MAGMA_FIDL_PRIORITY_REALTIME: u64 = 1024;

const ZX_RIGHT_SAME_RIGHTS: u32 = 1 << 31;
const ZX_CACHE_POLICY_WRITE_COMBINING: u32 = 2;
const ZX_VMO_OP_CACHE_INVALIDATE: u32 = 7;
const ZX_VMO_OP_CACHE_CLEAN: u32 = 8;

const DEVICE_NAMESPACES: [&str; 1] = ["/loader-gpu-devices/svc/magma/"];

const MAX_PATH_LEN: usize = 256;

type OpenInNamespaceCallback = unsafe extern "C" fn(name: *const c_char, handle: zx_handle_t) -> i32;

static OPEN_IN_NAMESPACE_CALLBACK: AtomicPtr<c_void> = AtomicPtr::new(null_mut());

pub fn init_open_in_namespace_callback(callback: *mut c_void) {
    OPEN_IN_NAMESPACE_CALLBACK.store(callback, Ordering::Release);
}

extern "C" {
    fn zx_channel_create(
        options: u32,
        out0: *mut zx_handle_t,
        out1: *mut zx_handle_t,
    ) -> zx_status_t;
    fn zx_channel_read(
        handle: zx_handle_t,
        options: u32,
        bytes: *mut c_void,
        handles: *mut zx_handle_t,
        num_bytes: u32,
        num_handles: u32,
        actual_bytes: *mut u32,
        actual_handles: *mut u32,
    ) -> zx_status_t;
    fn zx_handle_close(handle: zx_handle_t) -> zx_status_t;
    fn zx_event_create(options: u32, out: *mut zx_handle_t) -> zx_status_t;
    fn zx_object_signal(
        handle: zx_handle_t,
        clear_mask: zx_signals_t,
        set_mask: zx_signals_t,
    ) -> zx_status_t;
    fn zx_object_wait_one(
        handle: zx_handle_t,
        signals: zx_signals_t,
        deadline: zx_time_t,
        observed: *mut zx_signals_t,
    ) -> zx_status_t;
    fn zx_object_wait_many(
        items: *mut ZxWaitItem,
        num_items: usize,
        deadline: zx_time_t,
    ) -> zx_status_t;
    fn zx_deadline_after(nanoseconds: zx_duration_t) -> zx_time_t;
    fn zx_vmo_create(size: u64, options: u32, out: *mut zx_handle_t) -> zx_status_t;
    fn zx_vmo_get_size(handle: zx_handle_t, size: *mut u64) -> zx_status_t;
    fn zx_vmo_set_cache_policy(handle: zx_handle_t, cache_policy: u32) -> zx_status_t;
    fn zx_vmo_op_range(
        handle: zx_handle_t,
        op: u32,
        offset: u64,
        size: u64,
        buffer: *mut c_void,
        buffer_size: usize,
    ) -> zx_status_t;
    fn zx_handle_duplicate(
        handle: zx_handle_t,
        rights: u32,
        out: *mut zx_handle_t,
    ) -> zx_status_t;
    fn zx_vmo_read(
        handle: zx_handle_t,
        buffer: *mut c_void,
        offset: u64,
        buffer_size: usize,
    ) -> zx_status_t;

    fn magma_fidl_enumerate_devices(
        device_namespace: *const c_char,
        dir_channel: u32,
        max_devices: u32,
        path_size: u32,
        paths_out: *mut c_char,
        count_out: *mut u32,
    ) -> zx_status_t;
    fn magma_fidl_get_current_thread_koid() -> u64;
    fn magma_fidl_device_query(
        device_channel: u32,
        query_id: u64,
        result_buffer_out: *mut u32,
        result_out: *mut u64,
    ) -> zx_status_t;
    fn magma_fidl_device_connect2(
        device_channel: u32,
        client_id: u64,
        primary_channel_out: *mut u32,
    ) -> zx_status_t;
    fn magma_fidl_primary_enable_flow_control(primary_channel: u32) -> zx_status_t;
    fn magma_fidl_primary_flush(primary_channel: u32) -> zx_status_t;
    fn magma_fidl_primary_handle_one_event(
        primary_channel: u32,
        messages_consumed_out: *mut u64,
        memory_imported_out: *mut u64,
    ) -> zx_status_t;
    fn magma_fidl_primary_map_buffer(
        primary_channel: u32,
        hw_va: u64,
        buffer_id: u64,
        offset: u64,
        size: u64,
        flags: u64,
    ) -> zx_status_t;
    fn magma_fidl_primary_unmap_buffer(
        primary_channel: u32,
        hw_va: u64,
        buffer_id: u64,
    ) -> zx_status_t;
    fn magma_fidl_get_handle_koid(handle: u32, koid_out: *mut u64) -> zx_status_t;
    fn magma_fidl_primary_import_object(
        primary_channel: u32,
        handle: u32,
        object_type: u32,
        object_id: u64,
        flags: u64,
    ) -> zx_status_t;
    fn magma_fidl_primary_release_object(
        primary_channel: u32,
        object_id: u64,
        object_type: u32,
    ) -> zx_status_t;
    fn magma_fidl_vmar_map(vmo: u32, size: u64, addr_out: *mut usize) -> zx_status_t;
    fn magma_fidl_vmar_unmap(addr: usize, size: u64) -> zx_status_t;
    fn magma_fidl_primary_create_context2(
        primary_channel: u32,
        context_id: u32,
        priority: u64,
    ) -> zx_status_t;
    fn magma_fidl_primary_destroy_context(
        primary_channel: u32,
        context_id: u32,
    ) -> zx_status_t;
    fn magma_fidl_primary_execute_command(
        primary_channel: u32,
        context_id: u32,
        resources: *const MagmaFidlBufferRange,
        resource_count: u32,
        command_buffers: *const MagmaFidlCommandBuffer,
        command_buffer_count: u32,
        wait_semaphores: *const u64,
        wait_semaphore_count: u32,
        signal_semaphores: *const u64,
        signal_semaphore_count: u32,
        flags: u64,
    ) -> zx_status_t;
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct ZxWaitItem {
    handle: zx_handle_t,
    waitfor: zx_signals_t,
    pending: zx_signals_t,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct MagmaFidlBufferRange {
    buffer_id: u64,
    offset: u64,
    size: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct MagmaFidlCommandBuffer {
    resource_index: u32,
    _pad: u32,
    start_offset: u64,
}

pub fn zx_status_to_result(status: zx_status_t) -> Result<()> {
    match status {
        ZX_OK => Ok(()),
        ZX_ERR_INVALID_ARGS | ZX_ERR_BAD_HANDLE | ZX_ERR_WRONG_TYPE => Err(Error::InvalidArgs),
        ZX_ERR_ACCESS_DENIED => Err(Error::AccessDenied),
        ZX_ERR_NO_MEMORY | ZX_ERR_NO_RESOURCES => Err(Error::MemoryError),
        ZX_ERR_IO | ZX_ERR_PEER_CLOSED | ZX_ERR_CANCELED => Err(Error::ContextKilled),
        ZX_ERR_TIMED_OUT | ZX_ERR_SHOULD_WAIT => Err(Error::TimedOut),
        ZX_ERR_NOT_SUPPORTED => Err(Error::Unimplemented),
        ZX_ERR_INTERNAL | ZX_ERR_BAD_STATE | _ => Err(Error::InternalError),
    }
}

#[derive(Debug)]
pub struct ZxHandle(zx_handle_t);

impl ZxHandle {
    pub fn new(handle: zx_handle_t) -> Self {
        Self(handle)
    }

    pub fn raw(&self) -> zx_handle_t {
        self.0
    }

    pub fn release(mut self) -> zx_handle_t {
        let handle = self.0;
        self.0 = ZX_HANDLE_INVALID;
        handle
    }
}

impl Drop for ZxHandle {
    fn drop(&mut self) {
        if self.0 != ZX_HANDLE_INVALID {
            unsafe {
                zx_handle_close(self.0);
            }
        }
    }
}

fn magma_fuchsia_open(path: *const c_char, channel_out: *mut u32) -> zx_status_t {
    if path.is_null() || channel_out.is_null() {
        return ZX_ERR_INVALID_ARGS;
    }

    let callback_ptr = OPEN_IN_NAMESPACE_CALLBACK.load(Ordering::Acquire);
    if callback_ptr.is_null() {
        return ZX_ERR_NOT_SUPPORTED;
    }

    let mut client_end: zx_handle_t = ZX_HANDLE_INVALID;
    let mut server_end: zx_handle_t = ZX_HANDLE_INVALID;
    let status = unsafe { zx_channel_create(0, &mut client_end, &mut server_end) };
    if status != ZX_OK {
        return status;
    }
    let client_end = ZxHandle::new(client_end);

    let callback: OpenInNamespaceCallback = unsafe { std::mem::transmute(callback_ptr) };
    let res = unsafe { callback(path, server_end) };
    if res != 0 {
        return ZX_ERR_INTERNAL;
    }

    unsafe {
        *channel_out = client_end.release();
    }
    ZX_OK
}

#[derive(Default)]
struct FlowControlState {
    inflight_count: u64,
    inflight_bytes: u64,
}

pub struct PrimaryConnection {
    primary_channel: ZxHandle,
    max_inflight_messages: u64,
    max_inflight_bytes: u64,
    flow_control_enabled: bool,
    state: Mutex<FlowControlState>,
}

impl PrimaryConnection {
    pub fn new(
        primary_channel: ZxHandle,
        max_inflight_messages: u64,
        max_inflight_bytes: u64,
    ) -> Self {
        let mut flow_control_enabled = false;
        if max_inflight_messages != 0 && max_inflight_bytes != 0 {
            let status = unsafe { magma_fidl_primary_enable_flow_control(primary_channel.raw()) };
            if status == ZX_OK {
                flow_control_enabled = true;
            }
        }
        Self {
            primary_channel,
            max_inflight_messages,
            max_inflight_bytes,
            flow_control_enabled,
            state: Mutex::new(FlowControlState::default()),
        }
    }

    pub fn primary_raw(&self) -> zx_handle_t {
        self.primary_channel.raw()
    }

    pub fn log_peer_closed(&self) {
        let mut buf = [0u8; 64];
        let mut actual_bytes: u32 = 0;
        let mut actual_handles: u32 = 0;
        let mut epitaph: Option<zx_status_t> = None;
        loop {
            let status = unsafe {
                zx_channel_read(
                    self.primary_channel.raw(),
                    0,
                    buf.as_mut_ptr() as *mut c_void,
                    std::ptr::null_mut(),
                    buf.len() as u32,
                    0,
                    &mut actual_bytes,
                    &mut actual_handles,
                )
            };
            if status != ZX_OK {
                break;
            }
            // FIDL epitaph: 16-byte header (ordinal = 0xffffffff_ffffffff at bytes 8..16) + i32 error at 16..20.
            if actual_bytes >= 20 {
                let ordinal = u64::from_le_bytes(buf[8..16].try_into().unwrap_or([0; 8]));
                if ordinal == u64::MAX {
                    epitaph = Some(i32::from_le_bytes(buf[16..20].try_into().unwrap_or([0; 4])));
                }
            }
        }
        eprintln!(
            "FuchsiaPrimaryConnection: PEER_CLOSED (epitaph={:?})",
            epitaph
        );
    }

    fn should_wait(
        state: &FlowControlState,
        max_inflight_messages: u64,
        max_inflight_bytes: u64,
        new_bytes: u64,
    ) -> (bool, u64, u64) {
        let count = state.inflight_count + 1;
        let bytes = state.inflight_bytes + new_bytes;

        if count > max_inflight_messages {
            return (true, count, bytes);
        }

        if new_bytes != 0 && state.inflight_bytes < max_inflight_bytes / 2 {
            return (false, count, bytes);
        }

        (new_bytes != 0 && bytes > max_inflight_bytes, count, bytes)
    }

    #[allow(dead_code)]
    pub fn with_flow_control<F>(&self, new_bytes: u64, f: F) -> Result<()>
    where
        F: FnOnce(zx_handle_t) -> zx_status_t,
    {
        let mut state = self.state.lock().map_err(|_| Error::InternalError)?;
        self.flow_control(&mut state, new_bytes);
        let status = f(self.primary_channel.raw());
        if status == ZX_OK {
            self.update_flow_control(&mut state, new_bytes);
        }
        zx_status_to_result(status)
    }

    fn flow_control(&self, state: &mut FlowControlState, new_bytes: u64) {
        if !self.flow_control_enabled {
            return;
        }

        let (mut wait, _, _) = Self::should_wait(
            state,
            self.max_inflight_messages,
            self.max_inflight_bytes,
            new_bytes,
        );

        loop {
            let deadline = if wait {
                unsafe { zx_deadline_after(5_000_000_000) }
            } else {
                0
            };

            let mut observed: zx_signals_t = 0;
            let status = unsafe {
                zx_object_wait_one(
                    self.primary_channel.raw(),
                    ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                    deadline,
                    &mut observed,
                )
            };

            if status == ZX_OK {
                if (observed & ZX_CHANNEL_READABLE) != 0 {
                    let mut consumed = 0u64;
                    let mut imported = 0u64;
                    let ev_status = unsafe {
                        magma_fidl_primary_handle_one_event(
                            self.primary_channel.raw(),
                            &mut consumed,
                            &mut imported,
                        )
                    };
                    if ev_status != ZX_OK {
                        return;
                    }
                    state.inflight_count = state.inflight_count.saturating_sub(consumed);
                    state.inflight_bytes = state.inflight_bytes.saturating_sub(imported);
                } else if (observed & ZX_CHANNEL_PEER_CLOSED) != 0 {
                    return;
                }
            } else if status == ZX_ERR_TIMED_OUT {
                if wait {
                    continue;
                }
            } else {
                return;
            }

            (wait, _, _) = Self::should_wait(
                state,
                self.max_inflight_messages,
                self.max_inflight_bytes,
                new_bytes,
            );
            if !wait {
                break;
            }
        }
    }

    fn update_flow_control(&self, state: &mut FlowControlState, new_bytes: u64) {
        if !self.flow_control_enabled {
            return;
        }
        state.inflight_count += 1;
        state.inflight_bytes += new_bytes;
    }

    #[allow(dead_code)]
    pub fn flush(&self) -> Result<()> {
        let status = unsafe { magma_fidl_primary_flush(self.primary_channel.raw()) };
        zx_status_to_result(status)
    }
}

pub trait PlatformDevice {}

pub trait PlatformPhysicalDevice {}

#[derive(Debug)]
pub struct FuchsiaPhysicalDevice {
    device_channel: ZxHandle,
}

impl FuchsiaPhysicalDevice {
    pub fn new(device_channel: ZxHandle) -> Self {
        Self { device_channel }
    }

    pub fn query_simple(&self, query_id: u64) -> Result<u64> {
        let mut result_out = 0u64;
        let status = unsafe {
            magma_fidl_device_query(
                self.device_channel.raw(),
                query_id,
                null_mut(),
                &mut result_out,
            )
        };
        zx_status_to_result(status)?;
        Ok(result_out)
    }

    pub fn query_buffer(&self, query_id: u64) -> Result<ZxHandle> {
        let mut buffer_out: u32 = ZX_HANDLE_INVALID;
        let status = unsafe {
            magma_fidl_device_query(
                self.device_channel.raw(),
                query_id,
                &mut buffer_out,
                null_mut(),
            )
        };
        zx_status_to_result(status)?;
        Ok(ZxHandle::new(buffer_out))
    }

    fn query_intel_topology(&self) -> Option<(u64, u32, u64)> {
        let vmo = self.query_buffer(MAGMA_INTEL_GEN_QUERY_TOPOLOGY).ok()?;

        // struct magma_intel_gen_topology (packed): 4 x u32
        let mut header_bytes = [0u8; 16];
        let status = unsafe {
            zx_vmo_read(
                vmo.raw(),
                header_bytes.as_mut_ptr() as *mut c_void,
                0,
                header_bytes.len(),
            )
        };
        if status != ZX_OK {
            return None;
        }

        let max_slice_count = u32::from_le_bytes(header_bytes[0..4].try_into().ok()?);
        let max_subslice_count = u32::from_le_bytes(header_bytes[4..8].try_into().ok()?);
        let max_eu_count = u32::from_le_bytes(header_bytes[8..12].try_into().ok()?);
        let data_byte_count = u32::from_le_bytes(header_bytes[12..16].try_into().ok()?);

        if data_byte_count == 0 || data_byte_count > 4096 {
            return None;
        }

        let mut data = vec![0u8; data_byte_count as usize];
        let status = unsafe {
            zx_vmo_read(
                vmo.raw(),
                data.as_mut_ptr() as *mut c_void,
                header_bytes.len() as u64,
                data.len(),
            )
        };
        if status != ZX_OK {
            return None;
        }

        fn read_le_mask(data: &[u8], offset: &mut usize, num_bytes: usize) -> Option<u64> {
            if *offset + num_bytes > data.len() {
                return None;
            }
            let mut mask = 0u64;
            for i in 0..num_bytes.min(8) {
                mask |= (data[*offset + i] as u64) << (8 * i);
            }
            *offset += num_bytes;
            Some(mask)
        }

        let slice_bytes = (max_slice_count as usize).div_ceil(8);
        let subslice_bytes = (max_subslice_count as usize).div_ceil(8);
        let eu_bytes = (max_eu_count as usize).div_ceil(8);

        let mut offset = 0usize;
        let slice_mask = read_le_mask(&data, &mut offset, slice_bytes)?;

        let mut geo_dss_mask = 0u64;
        let mut eu_per_dss_mask = 0u64;

        for s in 0..max_slice_count {
            if s < 64 && (slice_mask & (1u64 << s)) != 0 {
                let ss_mask = read_le_mask(&data, &mut offset, subslice_bytes)?;
                for ss in 0..max_subslice_count {
                    if ss < 64 && (ss_mask & (1u64 << ss)) != 0 {
                        let dss = s.saturating_mul(max_subslice_count).saturating_add(ss);
                        if dss < 64 {
                            geo_dss_mask |= 1u64 << dss;
                        }
                        let eu_mask = read_le_mask(&data, &mut offset, eu_bytes)?;
                        eu_per_dss_mask |= eu_mask;
                    }
                }
            }
        }

        let total_dss = max_slice_count.saturating_mul(max_subslice_count);
        let geo_dss_num_bytes = total_dss.div_ceil(8).min(8);
        Some((geo_dss_mask, geo_dss_num_bytes, eu_per_dss_mask))
    }
}

impl PlatformPhysicalDevice for FuchsiaPhysicalDevice {}
impl AsVirtGpu for FuchsiaPhysicalDevice {}
impl BackendPhysicalDevice for FuchsiaPhysicalDevice {}

impl GenericPhysicalDevice for FuchsiaPhysicalDevice {
    fn create_device(
        self: Arc<Self>,
        device_info: &MagmaPhysicalDeviceInfo,
    ) -> Result<Arc<dyn BackendDevice>> {
        let device = FuchsiaDevice::new(self, device_info)?;
        Ok(Arc::new(device))
    }

    fn get_device_info(&self, info: &mut MagmaPhysicalDeviceInfo) -> Result<()> {
        let vendor_id = self.query_simple(MAGMA_QUERY_VENDOR_ID)? as u16;
        let device_id = self.query_simple(MAGMA_QUERY_DEVICE_ID)? as u16;
        eprintln!("get_device_info: vendor_id: 0x{:x}, device_id: 0x{:x}", vendor_id, device_id);

        info.bus_type = MAGMA_BUS_TYPE_PCI;
        info.vendor_id = TryFromBytes::try_read_from_bytes(&vendor_id.to_ne_bytes())
            .map_err(|_| Error::Unimplemented)?;
        info.device_id = device_id;
        Ok(())
    }

    fn get_queue_family_properties(&self) -> Result<Vec<MagmaQueueFamilyProperties>> {
        Ok(vec![MagmaQueueFamilyProperties::new(
            MagmaQueueFlags::Graphics | MagmaQueueFlags::Compute | MagmaQueueFlags::Transfer,
            1,
        )])
    }

    fn get_address_space_properties(&self) -> Result<MagmaAddressSpaceProperties> {
        let gtt_size = self
            .query_simple(MAGMA_INTEL_GEN_QUERY_GTT_SIZE)
            .unwrap_or(1u64 << 48);
        Ok(MagmaAddressSpaceProperties::new(0, gtt_size, 4096))
    }

    fn get_timestamp_properties(&self) -> Result<MagmaTimestampProperties> {
        let ts_freq = self
            .query_simple(MAGMA_INTEL_GEN_QUERY_TIMESTAMP_FREQUENCY)
            .unwrap_or(0);
        Ok(MagmaTimestampProperties::new(ts_freq))
    }

    fn get_sync_properties(&self) -> Result<MagmaSyncProperties> {
        Ok(MagmaSyncProperties::new(
            (MagmaSyncCapability::Binary
                | MagmaSyncCapability::CpuWait
                | MagmaSyncCapability::CpuSignal)
                .bits(),
            0,
        ))
    }

    fn query_vendor(
        &self,
        query_id: u64,
        buffer: Option<&mut [u8]>,
    ) -> Result<MagmaVendorQueryResult> {
        match query_id {
            MAGMA_INTEL_QUERY_DEVICE_INFO => {
                let (geo_dss_mask, geo_dss_num_bytes, eu_per_dss_mask) =
                    self.query_intel_topology().unwrap_or((0, 0, 0));
                let info = MagmaIntelDeviceInfo {
                    l3_banks: 0,
                    geo_dss_num_bytes,
                    geo_dss_mask,
                    eu_per_dss_mask,
                    ip_ver_major: 0,
                    ip_ver_minor: 0,
                    ip_ver_rev: 0,
                    config_flags: 0,
                };
                let bytes = info.as_bytes();
                let Some(buf) = buffer else {
                    return Ok(MagmaVendorQueryResult::Buffer(bytes.len()));
                };
                if buf.len() < bytes.len() {
                    return Err(Error::InvalidArgs);
                }
                buf[..bytes.len()].copy_from_slice(bytes);
                Ok(MagmaVendorQueryResult::Buffer(bytes.len()))
            }
            _ => Err(Error::Unimplemented),
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct MappedRange {
    pub buffer_id: u64,
    #[allow(dead_code)]
    pub gpu_va: u64,
    #[allow(dead_code)]
    pub buffer_offset: u64,
    #[allow(dead_code)]
    pub size: u64,
}

pub struct FuchsiaAddressSpace {
    connection: Arc<PrimaryConnection>,
    mappings: Arc<Mutex<BTreeMap<u64, MappedRange>>>,
    supports_unmap_buffer: bool,
}

impl FuchsiaAddressSpace {
    pub fn new(
        connection: Arc<PrimaryConnection>,
        mappings: Arc<Mutex<BTreeMap<u64, MappedRange>>>,
        supports_unmap_buffer: bool,
    ) -> Self {
        Self {
            connection,
            mappings,
            supports_unmap_buffer,
        }
    }
}

fn lookup_mapped_va(
    mappings: &Mutex<BTreeMap<u64, MappedRange>>,
    va: u64,
) -> Option<MappedRange> {
    let guard = mappings.lock().ok()?;
    let (_, range) = guard.range(..=va).next_back()?;
    if va < range.gpu_va.saturating_add(range.size) {
        Some(*range)
    } else {
        None
    }
}

impl GenericAddressSpace for FuchsiaAddressSpace {
    fn map_buffer_gpu(
        &self,
        buffer: &Arc<dyn BackendBuffer>,
        buffer_offset: u64,
        gpu_va: u64,
        size: u64,
        flags: MagmaGpuMapFlags,
    ) -> Result<()> {
        let buffer_id = buffer.object_id().ok_or(Error::InvalidArgs)?;
        let mut fidl_flags = 0u64;
        if flags.contains(MagmaGpuMapFlags::Read) {
            fidl_flags |= MAGMA_FIDL_MAP_FLAG_READ;
        }
        if flags.contains(MagmaGpuMapFlags::Write) {
            fidl_flags |= MAGMA_FIDL_MAP_FLAG_WRITE;
        }
        if flags.contains(MagmaGpuMapFlags::Execute) {
            fidl_flags |= MAGMA_FIDL_MAP_FLAG_EXECUTE;
        }
        if flags.contains(MagmaGpuMapFlags::GrowUp) || flags.contains(MagmaGpuMapFlags::GrowDown) {
            fidl_flags |= MAGMA_FIDL_MAP_FLAG_GROWABLE;
        }
        if fidl_flags == 0 {
            fidl_flags =
                MAGMA_FIDL_MAP_FLAG_READ | MAGMA_FIDL_MAP_FLAG_WRITE | MAGMA_FIDL_MAP_FLAG_EXECUTE;
        }

        self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_map_buffer(ch, gpu_va, buffer_id, buffer_offset, size, fidl_flags)
        })?;

        let mut mappings = self.mappings.lock().map_err(|_| Error::InternalError)?;
        mappings.insert(
            gpu_va,
            MappedRange {
                buffer_id,
                gpu_va,
                buffer_offset,
                size,
            },
        );
        Ok(())
    }

    fn unmap_buffer_gpu(&self, gpu_va: u64, _size: u64) -> Result<()> {
        let mapped = {
            let mut mappings = self.mappings.lock().map_err(|_| Error::InternalError)?;
            mappings.remove(&gpu_va)
        };

        let Some(mapped) = mapped else {
            return Ok(());
        };

        // msd-intel-gen does not implement MsdUnmapBuffer (returns
        // MAGMA_STATUS_UNIMPLEMENTED and closes the Primary channel); GPU
        // mappings are torn down when the buffer is released via ReleaseObject.
        if !self.supports_unmap_buffer {
            return Ok(());
        }

        self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_unmap_buffer(ch, gpu_va, mapped.buffer_id)
        })
    }
}

impl BackendAddressSpace for FuchsiaAddressSpace {}

struct FuchsiaMappedRegion {
    addr: usize,
    size: usize,
}

unsafe impl Send for FuchsiaMappedRegion {}
unsafe impl Sync for FuchsiaMappedRegion {}

unsafe impl MappedRegion for FuchsiaMappedRegion {
    fn as_ptr(&self) -> *mut u8 {
        self.addr as *mut u8
    }

    fn size(&self) -> usize {
        self.size
    }

    fn as_raw_mapping(&self) -> RawMapping {
        RawMapping {
            ptr: self.addr as u64,
            size: self.size as u64,
        }
    }
}

impl Drop for FuchsiaMappedRegion {
    fn drop(&mut self) {
        if self.addr != 0 && self.size != 0 {
            unsafe {
                magma_fidl_vmar_unmap(self.addr, self.size as u64);
            }
        }
    }
}

pub struct FuchsiaBuffer {
    connection: Arc<PrimaryConnection>,
    vmo: ZxHandle,
    object_id: u64,
    size: usize,
    map_info: Option<u32>,
}

impl FuchsiaBuffer {
    pub fn new(
        connection: Arc<PrimaryConnection>,
        create_info: &MagmaCreateBufferInfo,
    ) -> Result<Self> {
        let mut vmo_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status = unsafe { zx_vmo_create(create_info.size, 0, &mut vmo_raw) };
        zx_status_to_result(status)?;
        let vmo = ZxHandle::new(vmo_raw);

        if !create_info.is_cached() || create_info.is_scanout() {
            let status =
                unsafe { zx_vmo_set_cache_policy(vmo.raw(), ZX_CACHE_POLICY_WRITE_COMBINING) };
            zx_status_to_result(status)?;
        }

        Self::from_vmo(connection, vmo, create_info.get_map_info())
    }

    pub fn from_vmo(
        connection: Arc<PrimaryConnection>,
        vmo: ZxHandle,
        map_info: Option<u32>,
    ) -> Result<Self> {
        let mut actual_size: u64 = 0;
        let status = unsafe { zx_vmo_get_size(vmo.raw(), &mut actual_size) };
        zx_status_to_result(status)?;

        let mut object_id: u64 = 0;
        let status = unsafe { magma_fidl_get_handle_koid(vmo.raw(), &mut object_id) };
        zx_status_to_result(status)?;

        let mut dup_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status = unsafe { zx_handle_duplicate(vmo.raw(), ZX_RIGHT_SAME_RIGHTS, &mut dup_raw) };
        zx_status_to_result(status)?;
        let dup = ZxHandle::new(dup_raw);

        connection.with_flow_control(actual_size, |ch| unsafe {
            magma_fidl_primary_import_object(
                ch,
                dup.release(),
                MAGMA_FIDL_OBJECT_TYPE_BUFFER,
                object_id,
                0,
            )
        })?;

        Ok(Self {
            connection,
            vmo,
            object_id,
            size: actual_size.try_into()?,
            map_info,
        })
    }

    fn cache_op(&self, op: u32, ranges: &[MagmaMappedMemoryRange]) -> Result<()> {
        if ranges.is_empty() {
            let status = unsafe {
                zx_vmo_op_range(self.vmo.raw(), op, 0, self.size as u64, null_mut(), 0)
            };
            return zx_status_to_result(status);
        }
        for range in ranges {
            let status = unsafe {
                zx_vmo_op_range(
                    self.vmo.raw(),
                    op,
                    range.offset,
                    range.size,
                    null_mut(),
                    0,
                )
            };
            zx_status_to_result(status)?;
        }
        Ok(())
    }
}

impl Drop for FuchsiaBuffer {
    fn drop(&mut self) {
        let _ = self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_release_object(ch, self.object_id, MAGMA_FIDL_OBJECT_TYPE_BUFFER)
        });
    }
}

impl GenericBuffer for FuchsiaBuffer {
    fn map(self: Arc<Self>) -> Result<Arc<dyn MappedRegion>> {
        let mut addr: usize = 0;
        let status = unsafe { magma_fidl_vmar_map(self.vmo.raw(), self.size as u64, &mut addr) };
        zx_status_to_result(status)?;
        Ok(Arc::new(FuchsiaMappedRegion {
            addr,
            size: self.size,
        }))
    }

    fn export(&self) -> Result<MagmaGpuHandle> {
        let mut dup_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status =
            unsafe { zx_handle_duplicate(self.vmo.raw(), ZX_RIGHT_SAME_RIGHTS, &mut dup_raw) };
        zx_status_to_result(status)?;
        let os_handle = unsafe { OwnedDescriptor::from_raw_descriptor(dup_raw as RawDescriptor) };
        Ok(MagmaGpuHandle {
            os_handle,
            handle_type: MagmaHandleType::MemZircon.bits(),
        })
    }

    fn invalidate(&self, _sync_flags: u64, ranges: &[MagmaMappedMemoryRange]) -> Result<()> {
        self.cache_op(ZX_VMO_OP_CACHE_INVALIDATE, ranges)
    }

    fn flush(&self, _sync_flags: u64, ranges: &[MagmaMappedMemoryRange]) -> Result<()> {
        self.cache_op(ZX_VMO_OP_CACHE_CLEAN, ranges)
    }

    fn get_map_info(&self) -> Option<u32> {
        self.map_info
    }

    fn object_id(&self) -> Option<u64> {
        Some(self.object_id)
    }
}

impl BackendBuffer for FuchsiaBuffer {}

struct FuchsiaEvent {
    connection: Arc<PrimaryConnection>,
    event: ZxHandle,
    object_id: u64,
}

impl FuchsiaEvent {
    fn from_event(connection: Arc<PrimaryConnection>, event: ZxHandle) -> Result<Self> {
        let mut object_id: u64 = 0;
        let status = unsafe { magma_fidl_get_handle_koid(event.raw(), &mut object_id) };
        zx_status_to_result(status)?;

        let mut dup_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status =
            unsafe { zx_handle_duplicate(event.raw(), ZX_RIGHT_SAME_RIGHTS, &mut dup_raw) };
        zx_status_to_result(status)?;
        let dup = ZxHandle::new(dup_raw);

        connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_import_object(
                ch,
                dup.release(),
                MAGMA_FIDL_OBJECT_TYPE_SEMAPHORE,
                object_id,
                MAGMA_FIDL_IMPORT_FLAG_SEMAPHORE_ONE_SHOT,
            )
        })?;

        Ok(Self {
            connection,
            event,
            object_id,
        })
    }
}

impl Drop for FuchsiaEvent {
    fn drop(&mut self) {
        let _ = self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_release_object(
                ch,
                self.object_id,
                MAGMA_FIDL_OBJECT_TYPE_SEMAPHORE,
            )
        });
    }
}

pub struct FuchsiaSemaphore {
    connection: Arc<PrimaryConnection>,
    inner: Mutex<Arc<FuchsiaEvent>>,
    use_flags: MagmaSemaphoreUseFlags,
}

impl FuchsiaSemaphore {
    pub fn new(
        connection: Arc<PrimaryConnection>,
        info: &MagmaCreateSemaphoreInfo,
    ) -> Result<Self> {
        if MagmaSyncType::from(info.semaphore_type) == MagmaSyncType::Timeline {
            return Err(Error::Unimplemented);
        }

        let mut event_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status = unsafe { zx_event_create(0, &mut event_raw) };
        zx_status_to_result(status)?;
        let event = ZxHandle::new(event_raw);

        if info.initial_point != 0 {
            let status = unsafe { zx_object_signal(event.raw(), 0, ZX_EVENT_SIGNALED) };
            zx_status_to_result(status)?;
        }

        let fuchsia_event = Arc::new(FuchsiaEvent::from_event(connection.clone(), event)?);
        Ok(Self {
            connection,
            inner: Mutex::new(fuchsia_event),
            use_flags: info.use_flags,
        })
    }

    pub fn from_handle(
        connection: Arc<PrimaryConnection>,
        handle: MagmaGpuHandle,
    ) -> Result<Self> {
        let event_raw = handle.os_handle.into_raw_descriptor() as zx_handle_t;
        if event_raw == ZX_HANDLE_INVALID {
            return Err(Error::InvalidArgs);
        }
        let fuchsia_event = Arc::new(FuchsiaEvent::from_event(
            connection.clone(),
            ZxHandle::new(event_raw),
        )?);
        Ok(Self {
            connection,
            inner: Mutex::new(fuchsia_event),
            use_flags: MagmaSemaphoreUseFlags::Exportable,
        })
    }

    fn current_event(&self) -> Result<Arc<FuchsiaEvent>> {
        self.inner
            .lock()
            .map(|guard| guard.clone())
            .map_err(|_| Error::InternalError)
    }
}

impl GenericSemaphore for FuchsiaSemaphore {
    fn get_type(&self) -> MagmaSyncType {
        MagmaSyncType::Binary
    }

    fn wait(&self, abs_timeout_ns: u64) -> Result<()> {
        let ev = self.current_event()?;
        let deadline = abs_timeout_ns.min(i64::MAX as u64) as zx_time_t;
        let mut wait_items = [
            ZxWaitItem {
                handle: ev.event.raw(),
                waitfor: ZX_EVENT_SIGNALED,
                pending: 0,
            },
            ZxWaitItem {
                handle: self.connection.primary_raw(),
                waitfor: ZX_CHANNEL_PEER_CLOSED,
                pending: 0,
            },
        ];
        let status = unsafe {
            zx_object_wait_many(wait_items.as_mut_ptr(), wait_items.len(), deadline)
        };
        zx_status_to_result(status)?;
        if (wait_items[0].pending & ZX_EVENT_SIGNALED) != 0 {
            return Ok(());
        }
        if (wait_items[1].pending & ZX_CHANNEL_PEER_CLOSED) != 0 {
            self.connection.log_peer_closed();
            return Err(Error::ContextKilled);
        }
        Err(Error::InternalError)
    }

    fn signal(&self) -> Result<()> {
        let ev = self.current_event()?;
        let status = unsafe { zx_object_signal(ev.event.raw(), 0, ZX_EVENT_SIGNALED) };
        zx_status_to_result(status)
    }

    fn reset(&self) -> Result<()> {
        if !self.use_flags.contains(MagmaSemaphoreUseFlags::Exportable) {
            // Replace the underlying event with a fresh unsignaled one so that
            // an immediate reset after submit (e.g. vk_queue.c) cannot clear
            // ZX_EVENT_SIGNALED before the MSD consumes an in-flight wait on
            // the previous event. Primary.ReleaseObject on the dropped old
            // event is ordered strictly after prior ExecuteCommand messages on
            // the FIFO Primary channel.
            let mut event_raw: zx_handle_t = ZX_HANDLE_INVALID;
            let status = unsafe { zx_event_create(0, &mut event_raw) };
            zx_status_to_result(status)?;
            let new_event = Arc::new(FuchsiaEvent::from_event(
                self.connection.clone(),
                ZxHandle::new(event_raw),
            )?);
            let old_event = {
                let mut guard = self.inner.lock().map_err(|_| Error::InternalError)?;
                std::mem::replace(&mut *guard, new_event)
            };
            drop(old_event);
            return Ok(());
        }

        let ev = self.current_event()?;
        let status = unsafe { zx_object_signal(ev.event.raw(), ZX_EVENT_SIGNALED, 0) };
        zx_status_to_result(status)
    }

    fn export_fence(&self) -> Result<MagmaGpuHandle> {
        let ev = self.current_event()?;
        let mut dup_raw: zx_handle_t = ZX_HANDLE_INVALID;
        let status =
            unsafe { zx_handle_duplicate(ev.event.raw(), ZX_RIGHT_SAME_RIGHTS, &mut dup_raw) };
        zx_status_to_result(status)?;
        let os_handle = unsafe { OwnedDescriptor::from_raw_descriptor(dup_raw as RawDescriptor) };
        Ok(MagmaGpuHandle {
            os_handle,
            handle_type: MagmaHandleType::SignalZircon.bits(),
        })
    }

    fn import(&self, handle: MagmaGpuHandle) -> Result<()> {
        let event_raw = handle.os_handle.into_raw_descriptor() as zx_handle_t;
        if event_raw == ZX_HANDLE_INVALID {
            return Err(Error::InvalidArgs);
        }
        let new_event = Arc::new(FuchsiaEvent::from_event(
            self.connection.clone(),
            ZxHandle::new(event_raw),
        )?);
        let mut guard = self.inner.lock().map_err(|_| Error::InternalError)?;
        *guard = new_event;
        Ok(())
    }

    fn as_raw_handle(&self) -> Option<u32> {
        self.current_event().ok().map(|ev| ev.event.raw())
    }

    fn object_id(&self) -> Option<u64> {
        self.current_event().ok().map(|ev| ev.object_id)
    }

    fn use_flags(&self) -> MagmaSemaphoreUseFlags {
        self.use_flags
    }
}

impl AsVirtioSemaphore for FuchsiaSemaphore {}
impl BackendSemaphore for FuchsiaSemaphore {}

pub struct FuchsiaQueue {
    connection: Arc<PrimaryConnection>,
    mappings: Arc<Mutex<BTreeMap<u64, MappedRange>>>,
    context_id: u32,
}

impl FuchsiaQueue {
    pub fn new(
        connection: Arc<PrimaryConnection>,
        mappings: Arc<Mutex<BTreeMap<u64, MappedRange>>>,
        context_id: u32,
        info: &MagmaCreateQueueInfo,
    ) -> Result<Self> {
        let fidl_priority = match info.priority {
            MagmaQueuePriority::Low => MAGMA_FIDL_PRIORITY_LOW,
            MagmaQueuePriority::Medium => MAGMA_FIDL_PRIORITY_MEDIUM,
            MagmaQueuePriority::High => MAGMA_FIDL_PRIORITY_HIGH,
            MagmaQueuePriority::Realtime => MAGMA_FIDL_PRIORITY_REALTIME,
        };
        connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_create_context2(ch, context_id, fidl_priority)
        })?;
        Ok(Self {
            connection,
            mappings,
            context_id,
        })
    }
}

impl Drop for FuchsiaQueue {
    fn drop(&mut self) {
        let _ = self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_destroy_context(ch, self.context_id)
        });
    }
}

impl GenericQueue for FuchsiaQueue {
    fn submit_command(&self, submit_info: &MagmaSubmitInfo) -> Result<()> {
        let mut wait_ids: Vec<u64> = Vec::new();
        for sem in submit_info.sync_info.wait_semaphores() {
            if let Some(id) = sem.object_id() {
                wait_ids.push(id);
            }
        }

        let mut signal_ids: Vec<u64> = Vec::new();
        for sem in submit_info.sync_info.signal_semaphores() {
            if let Some(id) = sem.object_id() {
                signal_ids.push(id);
            }
        }

        let mut resources: Vec<MagmaFidlBufferRange> = Vec::new();
        let mut command_buffers: Vec<MagmaFidlCommandBuffer> = Vec::new();

        for payload in submit_info.payloads() {
            match payload {
                MagmaSubmitPayload::AddressSpace(as_info) => {
                    let mapped = lookup_mapped_va(&self.mappings, as_info.command_va)
                        .ok_or(Error::InvalidArgs)?;
                    let start_offset = as_info.command_va - mapped.gpu_va;
                    let resource_index = resources.len() as u32;
                    resources.push(MagmaFidlBufferRange {
                        buffer_id: mapped.buffer_id,
                        offset: mapped.buffer_offset,
                        size: mapped.size,
                    });
                    command_buffers.push(MagmaFidlCommandBuffer {
                        resource_index,
                        _pad: 0,
                        start_offset,
                    });
                }
                MagmaSubmitPayload::Buffer(buf_info) => {
                    let buffer_id = unsafe { buf_info.command_buffer.as_ref() }
                        .and_then(|b| b.inner().object_id())
                        .ok_or(Error::InvalidArgs)?;
                    let resource_index = resources.len() as u32;
                    resources.push(MagmaFidlBufferRange {
                        buffer_id,
                        offset: 0,
                        size: buf_info.start_offset.saturating_add(buf_info.length),
                    });
                    command_buffers.push(MagmaFidlCommandBuffer {
                        resource_index,
                        _pad: 0,
                        start_offset: buf_info.start_offset,
                    });
                }
                _ => {}
            }
        }

        if command_buffers.is_empty() {
            for sem in submit_info.sync_info.wait_semaphores() {
                sem.wait(u64::MAX)?;
                let _ = sem.reset();
            }
            for sem in submit_info.sync_info.signal_semaphores() {
                sem.signal()?;
            }
            return Ok(());
        }

        self.connection.with_flow_control(0, |ch| unsafe {
            magma_fidl_primary_execute_command(
                ch,
                self.context_id,
                resources.as_ptr(),
                resources.len() as u32,
                command_buffers.as_ptr(),
                command_buffers.len() as u32,
                wait_ids.as_ptr(),
                wait_ids.len() as u32,
                signal_ids.as_ptr(),
                signal_ids.len() as u32,
                0,
            )
        })
    }

    fn check_status(&self) -> Result<()> {
        let mut observed: zx_signals_t = 0;
        let status = unsafe {
            zx_object_wait_one(
                self.connection.primary_raw(),
                ZX_CHANNEL_PEER_CLOSED,
                0,
                &mut observed,
            )
        };
        if status == ZX_OK && (observed & ZX_CHANNEL_PEER_CLOSED) != 0 {
            return Err(Error::ContextKilled);
        }
        Ok(())
    }
}

impl BackendQueue for FuchsiaQueue {}

pub struct FuchsiaDevice {
    _physical_device: Arc<FuchsiaPhysicalDevice>,
    connection: Arc<PrimaryConnection>,
    mappings: Arc<Mutex<BTreeMap<u64, MappedRange>>>,
    next_context_id: AtomicU32,
    _info: MagmaPhysicalDeviceInfo,
}

impl FuchsiaDevice {
    pub fn new(
        physical_device: Arc<FuchsiaPhysicalDevice>,
        info: &MagmaPhysicalDeviceInfo,
    ) -> Result<Self> {
        let inflight_params = physical_device.query_simple(MAGMA_QUERY_MAXIMUM_INFLIGHT_PARAMS)?;
        let max_inflight_messages = inflight_params >> 32;
        let max_inflight_bytes = (inflight_params & 0xffff_ffff) * 1024 * 1024;

        let client_id = unsafe { magma_fidl_get_current_thread_koid() };
        let mut primary_raw: u32 = ZX_HANDLE_INVALID;
        let status = unsafe {
            magma_fidl_device_connect2(
                physical_device.device_channel.raw(),
                client_id,
                &mut primary_raw,
            )
        };
        zx_status_to_result(status)?;

        let connection = Arc::new(PrimaryConnection::new(
            ZxHandle::new(primary_raw),
            max_inflight_messages,
            max_inflight_bytes,
        ));

        Ok(Self {
            _physical_device: physical_device,
            connection,
            mappings: Arc::new(Mutex::new(BTreeMap::new())),
            next_context_id: AtomicU32::new(1),
            _info: *info,
        })
    }
}

impl PlatformDevice for FuchsiaDevice {}
impl BackendDevice for FuchsiaDevice {}

impl GenericDevice for FuchsiaDevice {
    fn create_address_space(self: Arc<Self>) -> Result<Arc<dyn BackendAddressSpace>> {
        let supports_unmap_buffer = (self._info.vendor_id as u16) != 0x8086;
        Ok(Arc::new(FuchsiaAddressSpace::new(
            self.connection.clone(),
            self.mappings.clone(),
            supports_unmap_buffer,
        )))
    }

    fn create_queue(
        self: Arc<Self>,
        _address_space: &Arc<dyn BackendAddressSpace>,
        info: &MagmaCreateQueueInfo,
    ) -> Result<Arc<dyn BackendQueue>> {
        let context_id = self.next_context_id.fetch_add(1, Ordering::Relaxed);
        let queue = FuchsiaQueue::new(
            self.connection.clone(),
            self.mappings.clone(),
            context_id,
            info,
        )?;
        Ok(Arc::new(queue))
    }

    fn create_buffer(
        self: Arc<Self>,
        create_info: &MagmaCreateBufferInfo,
    ) -> Result<Arc<dyn BackendBuffer>> {
        let buf = FuchsiaBuffer::new(self.connection.clone(), create_info)?;
        Ok(Arc::new(buf))
    }

    fn import(self: Arc<Self>, info: MagmaImportHandleInfo) -> Result<Arc<dyn BackendBuffer>> {
        let vmo_raw = info.handle.os_handle.into_raw_descriptor() as zx_handle_t;
        if vmo_raw == ZX_HANDLE_INVALID {
            return Err(Error::InvalidArgs);
        }
        let vmo = ZxHandle::new(vmo_raw);
        let buf = FuchsiaBuffer::from_vmo(
            self.connection.clone(),
            vmo,
            buffer_flags_get_map_info(info.common_flags),
        )?;
        Ok(Arc::new(buf))
    }

    fn create_semaphore(
        self: Arc<Self>,
        info: &MagmaCreateSemaphoreInfo,
    ) -> Result<Arc<dyn BackendSemaphore>> {
        let sem = FuchsiaSemaphore::new(self.connection.clone(), info)?;
        Ok(Arc::new(sem))
    }

    fn import_semaphore(
        self: Arc<Self>,
        info: MagmaImportHandleInfo,
    ) -> Result<Arc<dyn BackendSemaphore>> {
        let sem = FuchsiaSemaphore::from_handle(self.connection.clone(), info.handle)?;
        Ok(Arc::new(sem))
    }
}

fn enumerate_namespace(ns: &str) -> Result<Vec<String>> {
    eprintln!("enumerate_namespace called: {ns}");
    let c_ns = CString::new(ns).map_err(|_| Error::InvalidArgs)?;
    let mut dir_channel: u32 = ZX_HANDLE_INVALID;
    let status = magma_fuchsia_open(c_ns.as_ptr(), &mut dir_channel);
    zx_status_to_result(status)?;

    let max_devices = MAGMA_MAX_PHYSICAL_DEVICES as u32;
    let path_size = MAX_PATH_LEN as u32;
    let mut paths_buf = vec![0u8; (max_devices * path_size) as usize];
    let mut count: u32 = 0;

    let status = unsafe {
        magma_fidl_enumerate_devices(
            c_ns.as_ptr(),
            dir_channel,
            max_devices,
            path_size,
            paths_buf.as_mut_ptr() as *mut c_char,
            &mut count,
        )
    };
    zx_status_to_result(status)?;

    let mut paths = Vec::with_capacity(count as usize);
    for i in 0..(count as usize) {
        let offset = i * MAX_PATH_LEN;
        let slice = &paths_buf[offset..offset + MAX_PATH_LEN];
        if let Ok(c_str) = CStr::from_bytes_until_nul(slice) {
            if let Ok(s) = c_str.to_str() {
                paths.push(s.to_owned());
            }
        }
    }

    Ok(paths)
}

pub fn enumerate_devices() -> Result<Vec<PhysicalDevice>> {
    let mut device_paths = Vec::new();
    for ns in DEVICE_NAMESPACES {
        if let Ok(paths) = enumerate_namespace(ns) {
            if !paths.is_empty() {
                device_paths = paths;
                break;
            }
        }
    }

    let mut devices = Vec::new();
    for path in device_paths {
        let Ok(c_path) = CString::new(path) else {
            continue;
        };
        let mut dev_channel: u32 = ZX_HANDLE_INVALID;
        let status = magma_fuchsia_open(c_path.as_ptr(), &mut dev_channel);
        if status != ZX_OK || dev_channel == ZX_HANDLE_INVALID {
            continue;
        }

        let physical_device = Arc::new(FuchsiaPhysicalDevice::new(ZxHandle::new(dev_channel)));
        let mut info = MagmaPhysicalDeviceInfo::default();
        if physical_device.get_device_info(&mut info).is_err() {
            continue;
        }

        if let Ok(queue_families) = physical_device.get_queue_family_properties() {
            info.queue_family_count = queue_families.len().min(info.queue_families.len()) as u32;
            for (i, qf) in queue_families.iter().enumerate() {
                if i >= info.queue_families.len() {
                    break;
                }
                info.queue_families[i] = *qf;
            }
        }

        devices.push(PhysicalDevice::new(physical_device, info));
    }

    Ok(devices)
}

pub fn poll(items: &mut [MagmaPollItem], abs_timeout_ns: u64) -> Result<()> {
    if items.is_empty() {
        return Ok(());
    }

    // Keep semaphore Arcs alive across the blocking wait_many syscall.
    let mut held_sems = Vec::new();
    let mut wait_items = Vec::with_capacity(items.len());

    for item in items.iter_mut() {
        item.result = MagmaPollCondition::empty();
        match item.poll_type {
            MagmaPollType::Semaphore => {
                let sem = item.semaphore.as_ref().ok_or(Error::InvalidArgs)?;
                let sem_arc = sem.semaphore().clone();
                let handle = sem_arc.as_raw_handle().ok_or(Error::InvalidArgs)?;
                held_sems.push(sem_arc);
                let mut waitfor = 0u32;
                if item.condition.contains(MagmaPollCondition::Signaled) {
                    waitfor |= ZX_EVENT_SIGNALED;
                }
                wait_items.push(ZxWaitItem {
                    handle,
                    waitfor,
                    pending: 0,
                });
            }
            MagmaPollType::Handle => {
                let handle = item.handle as zx_handle_t;
                if handle == ZX_HANDLE_INVALID {
                    return Err(Error::InvalidArgs);
                }
                let mut waitfor = ZX_CHANNEL_PEER_CLOSED;
                if item.condition.contains(MagmaPollCondition::Readable) {
                    waitfor |= ZX_CHANNEL_READABLE;
                }
                wait_items.push(ZxWaitItem {
                    handle,
                    waitfor,
                    pending: 0,
                });
            }
        }
    }

    let deadline = abs_timeout_ns.min(i64::MAX as u64) as zx_time_t;
    let status =
        unsafe { zx_object_wait_many(wait_items.as_mut_ptr(), wait_items.len(), deadline) };
    zx_status_to_result(status)?;

    for (item, wait_item) in items.iter_mut().zip(wait_items.iter()) {
        match item.poll_type {
            MagmaPollType::Semaphore => {
                if (wait_item.pending & ZX_EVENT_SIGNALED) != 0 {
                    item.result |= MagmaPollCondition::Signaled;
                }
            }
            MagmaPollType::Handle => {
                if (wait_item.pending & ZX_CHANNEL_READABLE) != 0 {
                    item.result |= MagmaPollCondition::Readable;
                } else if (wait_item.pending & ZX_CHANNEL_PEER_CLOSED) != 0 {
                    return Err(Error::ContextKilled);
                }
            }
        }
    }

    Ok(())
}
