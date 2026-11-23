// SPDX-License-Identifier: Apache-2.0
//
// The cluster application: the sandboxed unit the rich UI's picture follows.
//
// It draws nothing. The meter the panel shows is the rich UI's (the A53
// Supervisor, supervisor/rich_ui, on the GPU) over the safety layer's (the
// MCU R5F); this application is what the platform isolates, watches and
// restarts, and the rich UI is shown while it runs. Until 2026-11-08 it also
// drew a meter of its own with Slint's software renderer, which reached the
// panel for the two seconds before the rich UI came up -- a third cluster
// the owner never wants to see again; that design and its renderer are gone.
//
// no_std, no threads, no kernel symbols: everything comes from the
// platform's capability system calls (the C shim in sdk/runtime) and the
// application's own heap partition.
//
// Faults are real and on request: a touch of the panel (on QEMU,
// `mcui touch <x> <y>`) makes it panic; the panic handler logs and executes
// BRK, and the Supervisor terminates only this application, then restarts it
// after its backoff. The rich UI goes with it while the safety layer keeps
// running. An empty tank is not a fault: the range index then reads none.
#![no_std]

extern crate alloc;

use core::alloc::{GlobalAlloc, Layout};
use core::fmt::Write;

// ---- ABI mirrors of include/cluster/abi.h ----

#[repr(C)]
pub struct AppContext {
    abi_major: u32,
    abi_minor: u32,
    app_id: [u8; 32],
    version: [u32; 3],
    capabilities: u64,
    heap_base: *mut u8,
    heap_size: usize,
    restart_count: u32,
    last_fault_reason: u32,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct InputEvent {
    type_: u32,
    x: i32,
    y: i32,
    code: u32,
    timestamp_ms: u64,
}

#[repr(C, packed)]
#[derive(Default, Clone, Copy)]
pub struct SensorValue {
    value: i32,
    flags: u32,
    timestamp_ms: u64,
}

const EV_INPUT: u32 = 1 << 1;
const EV_SENSOR: u32 = 1 << 2;
const EV_TERMINATE: u32 = 1 << 31;
const SENSOR_VALID: u32 = 1;
const SENSOR_FUEL_ML: u32 = 2;
const SENSOR_TRIP_M: u32 = 5;
const INPUT_TOUCH_DOWN: u32 = 1;

extern "C" {
    fn mcui_malloc(n: usize) -> *mut u8;
    fn mcui_free(p: *mut u8);
    fn mcui_trap(why: *const u8) -> !;
    fn rt_heap_init(ctx: *const AppContext);
    fn rt_input_read(ev: *mut InputEvent) -> i32;
    fn rt_sensor_read(id: u32, out: *mut SensorValue) -> i32;
    fn rt_time_get() -> u64;
    fn rt_wait(mask: u32, timeout_ms: u32) -> u32;
    fn rt_log(msg: *const u8, len: usize) -> i32;
}

// ---- allocator on top of the SDK heap (16-byte aligned blocks) ----

struct McuiAlloc;

unsafe impl GlobalAlloc for McuiAlloc {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        let align = l.align().max(16);
        let raw = mcui_malloc(l.size() + align + 16);
        if raw.is_null() {
            return raw;
        }
        let addr = (raw as usize + 16 + align - 1) & !(align - 1);
        *((addr - 8) as *mut usize) = raw as usize;
        addr as *mut u8
    }
    unsafe fn dealloc(&self, p: *mut u8, _l: Layout) {
        let raw = *((p as usize - 8) as *const usize);
        mcui_free(raw as *mut u8);
    }
}

#[global_allocator]
static ALLOC: McuiAlloc = McuiAlloc;

// ---- logging and panics ----

struct LogBuf {
    buf: [u8; 120],
    len: usize,
}

impl Write for LogBuf {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &b in s.as_bytes() {
            if self.len < self.buf.len() {
                self.buf[self.len] = b;
                self.len += 1;
            }
        }
        Ok(())
    }
}

fn log(args: core::fmt::Arguments) {
    let mut b = LogBuf { buf: [0; 120], len: 0 };
    let _ = b.write_fmt(args);
    unsafe {
        rt_log(b.buf.as_ptr(), b.len);
    }
}

macro_rules! applog {
    ($($t:tt)*) => { log(format_args!($($t)*)) };
}

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    applog!("panic: {}", info);
    unsafe { mcui_trap(b"rust panic\0".as_ptr()) }
}

fn sensor(id: u32) -> (i32, bool) {
    let mut v = SensorValue::default();
    let rc = unsafe { rt_sensor_read(id, &mut v) };
    let value = v.value;
    let flags = v.flags;
    (value, rc == 0 && (flags & SENSOR_VALID) != 0)
}

/// Metres driven per litre left: distance since the refuel x 1000 / fuel in
/// mL; none with an empty tank.
fn range_index(trip_m: i32, fuel_ml: i32) -> Option<i32> {
    trip_m.saturating_mul(1000).checked_div(fuel_ml)
}

#[no_mangle]
pub extern "C" fn cluster_app_main(ctx: *const AppContext) -> i32 {
    unsafe { rt_heap_init(ctx) };
    let restart = unsafe { (*ctx).restart_count };
    applog!("cluster start: restart {}", restart);

    let mut last_log_ms = 0u64;
    loop {
        let ev = unsafe { rt_wait(EV_INPUT | EV_SENSOR | EV_TERMINATE, 100) };
        if ev & EV_TERMINATE != 0 {
            return 0;
        }
        // A touch is the request for a fault.
        let mut e = InputEvent::default();
        while unsafe { rt_input_read(&mut e) } == 1 {
            if e.type_ == INPUT_TOUCH_DOWN {
                let (x, y) = (e.x, e.y);
                panic!("touch at {},{}: fault on request", x, y);
            }
        }

        let (fuel, fuel_valid) = sensor(SENSOR_FUEL_ML);
        let (trip, trip_valid) = sensor(SENSOR_TRIP_M);
        if fuel_valid && trip_valid {
            let ri = range_index(trip, fuel);
            let now = unsafe { rt_time_get() };
            if now.saturating_sub(last_log_ms) >= 60_000 {
                last_log_ms = now;
                match ri {
                    Some(ri) => applog!("range index {} m/L", ri),
                    None => applog!("range index -- (no fuel)"),
                }
            }
        }
    }
}
