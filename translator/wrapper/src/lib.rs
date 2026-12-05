use metal2vulkan::passes::Stage;
use std::ffi::CStr;
use std::os::raw::c_char;
use std::sync::atomic::{AtomicU32, Ordering};

// Every exported function runs inside guarded!: a panic must not unwind through the C ABI (that aborts the host process,
// and the host here is the window server). A panic becomes the function's failure value plus a message in the caller's
// error buffer, and the thread-local settings the next call would inherit are cleared. Do not build this crate with
// panic = "abort": the guard would then do nothing.
fn panic_text(p: &(dyn std::any::Any + Send)) -> String {
    if let Some(s) = p.downcast_ref::<&str>() { (*s).to_string() }
    else if let Some(s) = p.downcast_ref::<String>() { s.clone() }
    else { "unknown panic".to_string() }
}
unsafe fn write_err_text(err: *mut c_char, err_len: usize, msg: &str) {
    if !err.is_null() && err_len > 0 {
        let b = msg.as_bytes();
        let n = b.len().min(err_len - 1);
        std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, n);
        *err.add(n) = 0;
    }
}
fn reset_thread_state() {
    let _ = TG_LEN.try_with(|s| { if let Ok(mut l) = s.try_borrow_mut() { l.fill(0); } });
    let _ = RSC.try_with(|c| c.set(0));
    let _ = STAGE_IN.try_with(|c| c.set(Default::default()));
}
fn report_panic(err: *mut c_char, err_len: usize, p: &(dyn std::any::Any + Send)) {
    let msg = format!("translator panic: {}", panic_text(p));
    eprintln!("nvmtl_translate: {msg}");
    unsafe { write_err_text(err, err_len, &msg); }
    reset_thread_state();
}
macro_rules! guarded {
    ($fail:expr, $err:expr, $err_len:expr, $body:block) => {
        match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| $body)) {
            Ok(v) => v,
            Err(p) => { report_panic($err, $err_len, &*p); $fail }
        }
    };
}

static CAPS: AtomicU32 = AtomicU32::new(0);
#[no_mangle]
pub extern "C" fn nvmtl_translate_set_caps(caps: u32) { guarded!((), std::ptr::null_mut::<c_char>(), 0usize, { CAPS.store(caps, Ordering::Relaxed); }) }

const NVMTL_TG_MAX: usize = 32;
thread_local! {
    static TG_LEN: std::cell::RefCell<[u32; NVMTL_TG_MAX]> = const {
        std::cell::RefCell::new([0; NVMTL_TG_MAX])
    };
}

#[no_mangle]
pub extern "C" fn nvmtl_translate_set_threadgroup_lengths(lens: *const u32, count: u32) { guarded!((), std::ptr::null_mut::<c_char>(), 0usize, {
    let n = if lens.is_null() { 0 } else { (count as usize).min(NVMTL_TG_MAX) };
    TG_LEN.with(|storage| {
        let mut lengths = storage.borrow_mut();
        lengths.fill(0);
        for i in 0..n {
            lengths[i] = unsafe { *lens.add(i) };
        }
    });
}) }

fn threadgroup_lengths() -> Vec<(u32, u32)> {
    TG_LEN.with(|storage| {
        storage.borrow().iter().enumerate()
            .filter_map(|(i, &v)| (v != 0).then_some((i as u32, v)))
            .collect()
    })
}

// The pipeline's raster sample count, for air.get_num_samples (fragment shaders read it; ANGLE's WebGL shaders do).
// WAS: never set by the driver, so every such shader failed to translate ("requires TransformOptions::raster_sample_count")
// and WebGL pages said the browser has no WebGL. 0 = the plugin did not say: one sample, which is every pipeline without
// MSAA. The plugin can name the real count for an MSAA pipeline with nvmtl_translate_set_raster_sample_count.
thread_local! { static RSC: std::cell::Cell<u32> = const { std::cell::Cell::new(0) }; }
#[no_mangle]
pub extern "C" fn nvmtl_translate_set_raster_sample_count(n: u32) { guarded!((), std::ptr::null_mut::<c_char>(), 0usize, { RSC.with(|c| c.set(n)); }) }
fn apply_rsc(mut o: metal2vulkan::passes::TransformOptions) -> metal2vulkan::passes::TransformOptions {
    if o.raster_sample_count.is_none() {
        let n = RSC.with(|c| c.get());
        o.raster_sample_count = Some(if matches!(n, 1 | 2 | 4 | 8 | 16 | 32 | 64) { n } else { 1 });
    }
    o
}

// The compute pipeline's stage-input layout, for the next translation on this thread. The words are
// [attribute count, (attribute, buffer index, byte offset, MTLAttributeFormat) per attribute,
//  layout count, (buffer index, stride, MTLStepFunction, step rate) per layout]. A malformed or unsupported layout is
// refused (the call returns 0 and nothing is set) rather than half applied; count 0 clears it.
thread_local! { static STAGE_IN: std::cell::Cell<metal2vulkan::passes::KernelStageIn> = std::cell::Cell::new(Default::default()); }
#[no_mangle]
pub extern "C" fn nvmtl_translate_set_kernel_stage_in(words: *const u32, count: u32) -> u32 { guarded!(0, std::ptr::null_mut::<c_char>(), 0usize, {
    use metal2vulkan::passes::{KernelStageIn, StageInAttribute, StageInFormat as F, StageInLayout, StageInStep};
    if words.is_null() || count == 0 {
        STAGE_IN.with(|c| c.set(KernelStageIn::default()));
        return 1;
    }
    let w = unsafe { std::slice::from_raw_parts(words, count as usize) };
    let mut out = KernelStageIn::default();
    let mut at = 0usize;
    let mut take = |n: usize| { let s = w.get(at..at + n); at += n; s };
    let Some(&[na]) = take(1) else { return 0 };
    if na as usize > out.attributes.len() { return 0; }
    for i in 0..na as usize {
        let Some(&[attribute, buffer_index, offset, fmt]) = take(4) else { return 0 };
        let format = match fmt {
            9 => F::UChar4Normalized, 25 => F::Half2, 27 => F::Half4,
            28 => F::Float, 29 => F::Float2, 30 => F::Float3, 31 => F::Float4,
            32 => F::Int, 33 => F::Int2, 34 => F::Int3, 35 => F::Int4,
            36 => F::UInt, 37 => F::UInt2, 38 => F::UInt3, 39 => F::UInt4,
            _ => return 0,
        };
        out.attributes[i] = Some(StageInAttribute { attribute, buffer_index, offset, format });
    }
    let Some(&[nl]) = take(1) else { return 0 };
    if nl as usize > out.layouts.len() { return 0; }
    for i in 0..nl as usize {
        let Some(&[buffer_index, stride, step, rate]) = take(4) else { return 0 };
        let step = match step { 0 => StageInStep::Constant, 5 => StageInStep::GridX, 6 => StageInStep::GridY, _ => return 0 };
        out.layouts[i] = Some(StageInLayout { buffer_index, stride, step, rate: rate.max(1) });
    }
    STAGE_IN.with(|c| c.set(out));
    1
}) }

fn apply_tg(mut o: metal2vulkan::passes::TransformOptions) -> metal2vulkan::passes::TransformOptions {
    o = apply_rsc(o);
    o.kernel_stage_in = STAGE_IN.with(|c| c.get());
    // Bit 2 is an explicit guarantee from the plugin: no rate map can be created or bound.
    o.no_rasterization_rate_maps = CAPS.load(Ordering::Relaxed) & 4 != 0;
    // Bit 3: the plugin reserved heap slots 1..5 for typed dummies, so a null resource id may be redirected to them.
    o.typed_dummy_slots = CAPS.load(Ordering::Relaxed) & 8 != 0;
    for (index, length) in threadgroup_lengths() {
        match o.with_threadgroup_memory_length(index, length) {
            Ok(next) => o = next,
            Err(e) => { eprintln!("nvmtl_translate: threadgroup index {index} length {length} refused: {e}"); break; }
        }
    }
    o
}

fn formatless_options(ll: &str, st: Stage, caps: u32) -> Option<metal2vulkan::passes::TransformOptions> {
    use metal2vulkan::reflect::{ResourceAccess as A, ResourceKind as K};
    let refl = metal2vulkan::reflect_sanitized(ll, st, metal2vulkan::passes::TransformOptions::default()).ok()?;
    let mut idx: Vec<usize> = refl.bindings.iter().filter(|b| {
        (b.kind == K::StorageImage || (matches!(b.kind, K::TextureArray | K::EmbeddedArgBufferTexture) && b.access == Some(A::Storage)))
            && b.texture_shape.as_ref().is_some_and(|t| matches!(t.component, metal2vulkan::meta::TextureComponent::Float))
    }).filter_map(|b| usize::try_from(b.metal_index).ok()).collect();
    idx.sort_unstable(); idx.dedup();
    if idx.is_empty() { return None; }
    use metal2vulkan::reflect::{RuntimeStorageImageCapabilities as C, RuntimeStorageImageFormat as F, RuntimeStorageImageState as S};
    let mut o = metal2vulkan::passes::TransformOptions::default();
    let state = S { format: F::Bgra8Unorm, capabilities: C { storage_image: true, storage_image_atomic: false,
        read_without_format: caps & 1 != 0, write_without_format: caps & 2 != 0 } };
    for i in idx { if let Some(s) = o.runtime_storage_image_states.get_mut(i) { *s = Some(state); } }
    Some(o)
}
// The translator recurses over the shader's structure, and nvmtl_translate runs on the caller's thread: a secondary
// thread of an application has a 512 KB stack, which a large shader can exhaust (a SIGSEGV or an EXC_GUARD report inside
// the translator, with the application's own crash handler running on top of it). The work therefore runs on a thread
// made for it with a large stack, and a Rust panic comes back as an error instead of unwinding into the caller. The
// per-thread settings the plugin made before the call (threadgroup lengths, sample count, stage_in) are copied over.
// The stack is address space only; pages are touched as the recursion goes deep.
const TRANSLATE_STACK_BYTES: usize = 256 << 20;

struct CallerSettings { tg: [u32; NVMTL_TG_MAX], rsc: u32, stage_in: metal2vulkan::passes::KernelStageIn }

fn caller_settings() -> CallerSettings {
    CallerSettings {
        tg: TG_LEN.with(|s| *s.borrow()),
        rsc: RSC.with(|c| c.get()),
        stage_in: STAGE_IN.with(|c| c.get()),
    }
}

fn install_settings(c: &CallerSettings) {
    TG_LEN.with(|s| *s.borrow_mut() = c.tg);
    RSC.with(|r| r.set(c.rsc));
    STAGE_IN.with(|s| s.set(c.stage_in));
}

fn on_large_stack<R: Send>(stack_bytes: usize, f: impl FnOnce() -> R + Send) -> Result<R, String> {
    let settings = caller_settings();
    std::thread::scope(|scope| {
        let handle = std::thread::Builder::new()
            .name("nvmtl-translate".into())
            .stack_size(stack_bytes)
            .spawn_scoped(scope, move || {
                install_settings(&settings);
                f()
            })
            .map_err(|e| format!("could not start the translation thread: {e}"))?;
        handle.join().map_err(|p| {
            let what = p.downcast_ref::<&str>().map(|s| s.to_string())
                .or_else(|| p.downcast_ref::<String>().cloned())
                .unwrap_or_else(|| "unknown panic".to_string());
            format!("the translator panicked: {what}")
        })
    })
}

fn translate_one(ll: &str, st: Stage) -> Result<Vec<u8>, String> {
    on_large_stack(TRANSLATE_STACK_BYTES, || translate_one_here(ll, st))?
}

fn translate_one_here(ll: &str, st: Stage) -> Result<Vec<u8>, String> {
    // one parse per distinct text for the whole translation, its retries included
    metal2vulkan::with_parse_cache(|| translate_with_pointer_retry(ll, |ll| translate_one_as_written(ll, st)))
}

// Keep the same translation options on both attempts. In particular, the
// sampler-specialized path must retain pixel coordinates and A8 outputs.
fn translate_with_pointer_retry(
    ll: &str, translate: impl Fn(&str) -> Result<Vec<u8>, String>,
) -> Result<Vec<u8>, String> {
    match translate(ll) {
        Ok(v) => Ok(v),
        // A future loop-edge pointer load can refer to the same immutable local
        // object field as an earlier load. Before scalar replacement its source
        // is not yet emitted, so pointer-phi construction cannot recover that
        // identity. Inline the helpers and forward only fields whose sole store
        // dominates the reads and whose complete address-use graph is known.
        Err(e) if e.contains("pointer merge storage mismatch")
            || (e.contains("pointer phi") && e.contains("differing structural sources")) =>
        {
            let Some(inlined) = metal2vulkan::inline_and_forward_object_fields(ll) else { return Err(e) };
            dump_retry_ll(&inlined);
            translate(&inlined)
                .map_err(|retry| format!("{e}; retry with immutable local pointer fields forwarded: {retry}"))
        }
        // A module whose pointers (a sampler's address in an argument buffer, a threadgroup array's address) reach their use
        // only through a local object's fields gets one retry with its helpers inlined and those fields forwarded, and
        // samplers in argument buffers read from the sampler heap. Only a failure gets here, so a module that translates as
        // written never changes.
        //
        // A sampler in an argument buffer that also holds buffer pointers ("is not a sampler"), or in an array of samplers
        // there ("exact sampler state was not recovered"), fails the same way with no helper to inline: it gets the retry
        // on its text as written, its argument-buffer samplers read from the sampler heap.
        Err(e) if e.contains("sampler operand is a pointer") || e.contains("pointer placeholder")
            || e.contains("missing pointer storage") || e.contains("sampler operand is not a sampler")
            || e.contains("runtime sampler specialization cannot recover an exact state after pointer selection")
            // ANGLE's user main left as a call takes the uniform-buffer pointer as an argument, which the emitter types
            // two ways (#406's "owned IAdd operands", #419; patch by eisda); inlined, the pointer never crosses a call
            || e.contains("owned OpFunctionCall argument type disagrees") || e.contains("owned IAdd operands do not match")
            || (e.contains("owned AccessChain") && e.contains("references undefined id")) =>
        {
            let inlined = metal2vulkan::inline_and_forward_object_fields(ll);
            if inlined.is_none() && !e.contains("sampler operand") { return Err(e) }
            let retry = inlined.as_deref().unwrap_or(ll);
            // NVMTL_DUMP_RETRY_LL=<file>: the retry's input text, to inspect what inlining and forwarding produced
            dump_retry_ll(retry);
            let how = if inlined.is_some() { "with helpers inlined and object fields forwarded" }
                      else { "with argument-buffer samplers from the sampler heap" };
            // The call-crossing failures hold no argument-buffer sampler; in the sampler-heap mode their inlined
            // uniform-buffer read came out as a null constant (#419), so the ordinary translation goes first for them.
            let call_crossing = e.contains("owned OpFunctionCall argument type disagrees")
                || e.contains("owned IAdd operands do not match") || e.contains("references undefined id");
            if call_crossing {
                if let Some(text) = inlined.as_deref() {
                    if let Ok(v) = translate(text) { return Ok(v); }
                }
            }
            metal2vulkan::with_argument_buffer_samplers(|| translate(retry))
                // Forwarding can hand the entry's own [[sampler]] straight to the sample call, the shape Metal's inliner
                // leaves; such a module reads no sampler from an argument buffer, so it gets the ordinary translation.
                .or_else(|e2| match inlined.as_deref() {
                    Some(text) => translate(text).map_err(|e3| format!("{e2}; as ordinary samplers: {e3}")),
                    None => Err(e2),
                })
                .map_err(|e2| format!("{e}; retry {how}: {e2}"))
        }
        Err(e) => Err(e),
    }
}

fn translate_one_as_written(ll: &str, st: Stage) -> Result<Vec<u8>, String> {
    let caps = CAPS.load(Ordering::Relaxed);
    if let Some(o) = if caps != 0 { formatless_options(ll, st, caps) } else { None } {
        match metal2vulkan::translate_native_no_retry_constructed_with_options(ll, st, apply_tg(o)) {
            Ok(v) => return Ok(v),
            Err(e) => eprintln!("nvmtl_translate: formatless storage images refused, falling back: {e}"),
        }
    }
    metal2vulkan::translate_native_no_retry_constructed_with_options(ll, st, apply_tg(metal2vulkan::passes::TransformOptions::default()))
}

#[no_mangle]
pub extern "C" fn nvmtl_translate(
    ll: *const c_char, stage: *const c_char, out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let n = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, n);
            *err.add(n) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    match translate_one(ll, st) {
        Ok(spv) => {
            let mut b = spv.into_boxed_slice();
            unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
            std::mem::forget(b);
            0
        }
        Err(e) => { dump_failed(ll, st, &e); set_err(&e); -1 }
    }
}) }

// A kernel that fails inside an app (Geekbench's OpenCL convolve) cannot be reproduced offline without its AIR.
// NVMTL_DUMP_FAILED_DIR=<dir> writes the input and the error beside it; unset, this costs one env read on failure only.
// The two dump hooks write files named by the environment, so they exist only in debug builds and builds made with
// the diag-dump feature; a release plugin never writes where its environment points.
#[cfg(any(debug_assertions, feature = "diag-dump"))]
fn dump_retry_ll(text: &str) {
    if let Some(path) = std::env::var_os("NVMTL_DUMP_RETRY_LL") { let _ = std::fs::write(path, text); }
}
#[cfg(not(any(debug_assertions, feature = "diag-dump")))]
fn dump_retry_ll(_text: &str) {}
#[cfg(not(any(debug_assertions, feature = "diag-dump")))]
fn dump_failed(_ll: &str, _st: Stage, _e: &str) {}
#[cfg(any(debug_assertions, feature = "diag-dump"))]
fn dump_failed(ll: &str, st: Stage, e: &str) {
    let Some(dir) = std::env::var_os("NVMTL_DUMP_FAILED_DIR") else { return };
    use std::hash::{Hash, Hasher};
    let mut h = std::collections::hash_map::DefaultHasher::new();
    ll.hash(&mut h);
    let base = std::path::Path::new(&dir).join(format!("{:016x}-{:?}", h.finish(), st));
    if let Err(w) = std::fs::write(base.with_extension("ll"), ll).and_then(|_| std::fs::write(base.with_extension("err"), e)) {
        eprintln!("nvmtl_translate: NVMTL_DUMP_FAILED_DIR write failed: {w}");
    }
}

#[no_mangle]
pub extern "C" fn nvmtl_translate_free(p: *mut u8, len: usize) { guarded!((), std::ptr::null_mut::<c_char>(), 0usize, {
    if !p.is_null() { unsafe { drop(Box::from_raw(std::slice::from_raw_parts_mut(p, len))); } }
}) }

#[no_mangle]
pub extern "C" fn nvmtl_visible_refs(
    ll: *const c_char, out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let syms = match metal2vulkan::linked_functions::visible_function_reference_symbols(ll) {
        Ok(v) => v, Err(e) => { set_err(&e); return -1; }
    };
    let json = match serde_json::to_vec(&syms) { Ok(v) => v, Err(e) => { set_err(&e.to_string()); return -1; } };
    let mut b = json.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_link_visible(
    ll: *const c_char, stage: *const c_char,
    syms: *const *const c_char, mods: *const *const c_char, n: usize,
    out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    if n > 0 && (syms.is_null() || mods.is_null()) { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    let mut linkage = metal2vulkan::linked_functions::LinkedFunctionLinkage::default();
    for i in 0..n {
        let (sp, mp) = unsafe { (*syms.add(i), *mods.add(i)) };
        if sp.is_null() || mp.is_null() { set_err("null symbol or module"); return -1; }
        let symbol = match unsafe { CStr::from_ptr(sp) }.to_str() { Ok(s) => s.to_string(), Err(_) => { set_err("symbol is not utf-8"); return -1; } };
        let module_ll = match unsafe { CStr::from_ptr(mp) }.to_str() { Ok(s) => s.to_string(), Err(_) => { set_err("module is not utf-8"); return -1; } };
        linkage.visible_references.push(metal2vulkan::linked_functions::LinkedFunctionReference { symbol, module_ll });
    }
    let linked = match metal2vulkan::specialize_linked_module(ll, st, &linkage) {
        Ok(v) => v, Err(e) => { set_err(&format!("link: {e}")); return -1; }
    };
    let mut v = linked.into_bytes(); v.push(0);
    let mut b = v.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_link_externs(
    ll: *const c_char, mods: *const *const c_char, n: usize,
    out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || out.is_null() || out_len.is_null() || (n > 0 && mods.is_null()) { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let mut modules = Vec::with_capacity(n);
    for i in 0..n {
        let mp = unsafe { *mods.add(i) };
        if mp.is_null() { set_err("null module"); return -1; }
        match unsafe { CStr::from_ptr(mp) }.to_str() { Ok(s) => modules.push(s.to_string()), Err(_) => { set_err("module is not utf-8"); return -1; } }
    }
    let linked = match metal2vulkan::linked_functions::link_extern_definitions(ll, &modules) {
        Ok(v) => v, Err(e) => { set_err(&format!("extern link: {e}")); return -1; }
    };
    let mut v = linked.into_bytes(); v.push(0);
    let mut b = v.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_lower_mesh(
    ll: *const c_char, entry: *const c_char,
    out_k: *mut *mut u8, out_k_len: *mut usize, out_v: *mut *mut u8, out_v_len: *mut usize,
    layout: *mut u32, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || entry.is_null() || out_k.is_null() || out_k_len.is_null() || out_v.is_null() || out_v_len.is_null() || layout.is_null() { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let entry = match unsafe { CStr::from_ptr(entry) }.to_str() { Ok(s) => s, Err(_) => { set_err("entry is not utf-8"); return -1; } };
    let m = match metal2vulkan::mesh_lower::lower_mesh(ll, entry) { Ok(m) => m, Err(e) => { set_err(&e); return -1; } };
    let give = |text: String, o: *mut *mut u8, ol: *mut usize| {
        let mut v = text.into_bytes(); v.push(0);
        let mut b = v.into_boxed_slice();
        unsafe { *o = b.as_mut_ptr(); *ol = b.len(); }
        std::mem::forget(b);
    };
    let l = &m.layout;
    for (i, x) in [l.nv, l.np, l.k, l.vs, l.ps, l.idx_off, l.block].into_iter().enumerate() { unsafe { *layout.add(i) = x; } }
    give(m.kernel_ll, out_k, out_k_len);
    give(m.vertex_ll, out_v, out_v_len);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_lower_mesh2(
    obj_ll: *const c_char, obj_entry: *const c_char, ll: *const c_char, entry: *const c_char,
    mode: u32, cap: u32,
    out_o: *mut *mut u8, out_o_len: *mut usize,
    out_k: *mut *mut u8, out_k_len: *mut usize, out_v: *mut *mut u8, out_v_len: *mut usize,
    layout: *mut u32, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    use metal2vulkan::mesh_lower::*;
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || entry.is_null() || out_k.is_null() || out_k_len.is_null() || out_v.is_null() || out_v_len.is_null() || layout.is_null() { return -1; }
    let text = |p: *const c_char, what: &str| -> Result<String, String> {
        if p.is_null() { return Err(format!("{what} is null")); }
        unsafe { CStr::from_ptr(p) }.to_str().map(|s| s.to_string()).map_err(|_| format!("{what} is not utf-8"))
    };
    let ll = match text(ll, "ll") { Ok(s) => s, Err(e) => { set_err(&e); return -1; } };
    let entry = match text(entry, "entry") { Ok(s) => s, Err(e) => { set_err(&e); return -1; } };
    let link = match mode { 0 => Link::Direct, 1 => Link::Object, 2 => Link::Indirect, _ => { set_err("mode must be 0|1|2"); return -1; } };
    if link != Link::Direct && cap == 0 { set_err("a linked mesh needs a threadgroup cap > 0"); return -1; }
    let mut obj: Option<(String, String)> = None;
    let rs = match link {
        Link::Direct => 0,
        Link::Indirect => {
            match payload_len(&ll, &entry) { Ok(0) => {}, Ok(n) => { set_err(&format!("mesh {entry} reads a {n}-byte payload but is drawn without an object stage")); return -1; }, Err(e) => { set_err(&e); return -1; } }
            record_stride(0)
        }
        Link::Object => {
            if out_o.is_null() || out_o_len.is_null() { return -1; }
            let ol = match text(obj_ll, "obj_ll") { Ok(s) => s, Err(e) => { set_err(&e); return -1; } };
            let oe = match text(obj_entry, "obj_entry") { Ok(s) => s, Err(e) => { set_err(&e); return -1; } };
            let op = match payload_len(&ol, &oe) { Ok(n) => n, Err(e) => { set_err(&e); return -1; } };
            let mp = match payload_len(&ll, &entry) { Ok(n) => n, Err(e) => { set_err(&e); return -1; } };
            if mp > op { set_err(&format!("mesh {entry} reads a {mp}-byte payload but object {oe} declares {op}")); return -1; }
            obj = Some((ol, oe));
            record_stride(op)
        }
    };
    let m = match lower_mesh_linked(&ll, &entry, link, rs, cap) { Ok(m) => m, Err(e) => { set_err(&e); return -1; } };
    let o_text = match &obj {
        Some((ol, oe)) => match lower_object(ol, oe, &m.layout, m.tr, rs) { Ok(t) => Some(t), Err(e) => { set_err(&e); return -1; } },
        None => None,
    };
    let give = |text: String, o: *mut *mut u8, ol: *mut usize| {
        let mut v = text.into_bytes(); v.push(0);
        let mut b = v.into_boxed_slice();
        unsafe { *o = b.as_mut_ptr(); *ol = b.len(); }
        std::mem::forget(b);
    };
    let l = &m.layout;
    for (i, x) in [l.nv, l.np, l.k, l.vs, l.ps, l.idx_off, l.block, m.tr, rs].into_iter().enumerate() { unsafe { *layout.add(i) = x; } }
    if let Some(t) = o_text { give(t, out_o, out_o_len); }
    give(m.kernel_ll, out_k, out_k_len);
    give(m.vertex_ll, out_v, out_v_len);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_link_runtime(
    ll: *const c_char, stage: *const c_char,
    refs: *const *const c_char, ref_mods: *const *const c_char, nref: usize,
    cands: *const *const c_char, cand_mods: *const *const c_char, ncand: usize,
    out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    if (nref > 0 && (refs.is_null() || ref_mods.is_null())) || (ncand > 0 && (cands.is_null() || cand_mods.is_null())) { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    let pair = |a: *const *const c_char, b: *const *const c_char, i: usize| -> Result<(String, String), String> {
        let (sp, mp) = unsafe { (*a.add(i), *b.add(i)) };
        if sp.is_null() || mp.is_null() { return Err("null symbol or module".into()); }
        let s = unsafe { CStr::from_ptr(sp) }.to_str().map_err(|_| "symbol is not utf-8".to_string())?.to_string();
        let m = unsafe { CStr::from_ptr(mp) }.to_str().map_err(|_| "module is not utf-8".to_string())?.to_string();
        Ok((s, m))
    };
    let mut references = Vec::with_capacity(nref);
    for i in 0..nref {
        match pair(refs, ref_mods, i) {
            Ok((symbol, module_ll)) => references.push(metal2vulkan::linked_functions::LinkedFunctionReference { symbol, module_ll }),
            Err(e) => { set_err(&e); return -1; }
        }
    }
    let mut candidates = Vec::with_capacity(ncand);
    for i in 0..ncand {
        match pair(cands, cand_mods, i) { Ok(p) => candidates.push(p), Err(e) => { set_err(&e); return -1; } }
    }
    let linked = match metal2vulkan::specialize_runtime_table_module(ll, st, references, &candidates) {
        Ok(v) => v, Err(e) => { set_err(&format!("runtime-table link: {e}")); return -1; }
    };
    let mut v = linked.into_bytes(); v.push(0);
    let mut b = v.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_translate_fc(
    ll: *const c_char, stage: *const c_char,
    indices: *const u32, sizes: *const u32, payloads: *const *const u8, n: usize,
    out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    if n > 0 && (indices.is_null() || sizes.is_null() || payloads.is_null()) { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    let mut values: Vec<(u32, Vec<u8>)> = Vec::with_capacity(n);
    for i in 0..n {
        let idx = unsafe { *indices.add(i) };
        let len = unsafe { *sizes.add(i) } as usize;
        let ptr = unsafe { *payloads.add(i) };
        if ptr.is_null() { set_err("null payload"); return -1; }
        values.push((idx, unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec()));
    }
    let specialized = match metal2vulkan::specialize_air_function_constants(ll, &values) {
        Ok(v) => v,
        Err(e) => { set_err(&format!("AIR specialization: {e}")); return -1; }
    };
    // A library may declare `[[visible]]` function references that only a function-constant-disabled
    // path calls. The pre-emit refusal is a TEXT search for `.MTL_VISIBLE_FN_REF`, so it fired on such a
    // module even once the constants had folded the caller away, and every system process that ships one
    // lost the pipeline (loginwindow, Spotlight, icon services, Dock, measured on GA102 and GB206 10-17).
    // Closing the graph against an EMPTY linkage renames each unsupplied stub off `.MTL_VISIBLE_FN_REF`,
    // so a dead reference folds away here and a LIVE one is still refused at emission, by name. That is
    // the contract batch 51 already uses for a partly supplied pipeline; a pipeline that really links
    // functions arrives through nvmtl_translate_linked and does not reach this path.
    let specialized = match metal2vulkan::linked_functions::specialize_visible_function_references(
        specialized.as_ref(),
        &metal2vulkan::linked_functions::LinkedFunctionLinkage::default(),
    ) {
        Ok(v) => v,
        Err(e) => { set_err(&format!("visible function reference: {e}")); return -1; }
    };
    match translate_one(specialized.as_str(), st) {
        Ok(spv) => {
            let mut b = spv.into_boxed_slice();
            unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
            std::mem::forget(b);
            0
        }
        Err(e) => { set_err(&e); -1 }
    }
}) }

/// Fixes the function-constant values of a module made by nvmtl_translate_spec (no translation, one pass over the words).
/// `table` is the table nvmtl_translate_spec returned for that module, `table_len` its length in BYTES; the values are the
/// ones nvmtl_translate_fc takes. A constant left out of the set reads as zero and as not defined.
#[no_mangle]
pub extern "C" fn nvmtl_spec_apply(
    spv: *const u8, spv_len: usize, table: *const u8, table_len: usize,
    indices: *const u32, sizes: *const u32, payloads: *const *const u8, n: usize,
    out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if spv.is_null() || table.is_null() || out.is_null() || out_len.is_null() || table_len % 20 != 0 { return -1; }
    if n > 0 && (indices.is_null() || sizes.is_null() || payloads.is_null()) { return -1; }
    let tb = unsafe { std::slice::from_raw_parts(table, table_len) };
    let w = |c: &[u8], i: usize| u32::from_le_bytes([c[i * 4], c[i * 4 + 1], c[i * 4 + 2], c[i * 4 + 3]]);
    let entries: Vec<metal2vulkan::SpecConstantEntry> = tb.chunks_exact(20).map(|c| metal2vulkan::SpecConstantEntry {
        fc_index: w(c, 0), lane: w(c, 1), spec_id: w(c, 2), size: w(c, 3), byte_offset: w(c, 4) }).collect();
    let mut values: Vec<(u32, Vec<u8>)> = Vec::with_capacity(n);
    for i in 0..n {
        let (idx, len, ptr) = unsafe { (*indices.add(i), *sizes.add(i) as usize, *payloads.add(i)) };
        if ptr.is_null() { set_err("null payload"); return -1; }
        values.push((idx, unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec()));
    }
    match metal2vulkan::apply_function_constant_values(unsafe { std::slice::from_raw_parts(spv, spv_len) }, &entries, &values) {
        Ok(v) => {
            let mut b = v.into_boxed_slice();
            unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
            std::mem::forget(b);
            0
        }
        Err(e) => { set_err(&e); -1 }
    }
}) }

/// Translates AIR once, whatever its function constants will be, into SPIR-V whose function constants are
/// specialization constants (see `specialize_function_constants_as_spec_ids`). `table` receives five u32 per constant:
/// function-constant index, lane, SpecId, size in bytes, byte offset inside that constant's payload; `table_len` is its
/// length in BYTES. Free both with nvmtl_translate_free. A module without function constants is an error (-1): it has
/// nothing to specialize and goes through nvmtl_translate.
#[no_mangle]
pub extern "C" fn nvmtl_translate_spec(
    ll: *const c_char, stage: *const c_char,
    out: *mut *mut u8, out_len: *mut usize, table: *mut *mut u8, table_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() || table.is_null() || table_len.is_null() { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    // the same visible-function closure as nvmtl_translate_fc: an unsupplied stub must not stay a live reference
    let closed = match metal2vulkan::linked_functions::specialize_visible_function_references(
        ll, &metal2vulkan::linked_functions::LinkedFunctionLinkage::default(),
    ) {
        Ok(v) => v,
        Err(e) => { set_err(&format!("visible function reference: {e}")); return -1; }
    };
    let spv = match translate_one(closed.as_str(), st) { Ok(v) => v, Err(e) => { set_err(&e); return -1; } };
    let (spv, entries) = match metal2vulkan::specialize_function_constants_as_spec_ids(&spv) {
        Ok(v) => v,
        Err(e) => { set_err(&e); return -1; }
    };
    let mut tb: Vec<u8> = Vec::with_capacity(entries.len() * 20);
    for e in &entries {
        for w in [e.fc_index, e.lane, e.spec_id, e.size, e.byte_offset] { tb.extend_from_slice(&w.to_le_bytes()); }
    }
    let mut b = spv.into_boxed_slice();
    let mut t = tb.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); *table = t.as_mut_ptr(); *table_len = t.len(); }
    std::mem::forget(b);
    std::mem::forget(t);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_reflect(
    ll: *const c_char, stage: *const c_char,
    out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    let refl = match metal2vulkan::reflect_sanitized(ll, st, metal2vulkan::passes::TransformOptions::default()) {
        Ok(r) => r,
        Err(e) => { set_err(&e); return -1; }
    };
    let json = match serde_json::to_vec(&refl) { Ok(v) => v, Err(e) => { set_err(&e.to_string()); return -1; } };
    let mut b = json.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

#[no_mangle]
pub extern "C" fn nvmtl_reflect_fc(
    ll: *const c_char, stage: *const c_char,
    indices: *const u32, sizes: *const u32, payloads: *const *const u8, n: usize,
    out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let set_err = |msg: &str| unsafe {
        if !err.is_null() && err_len > 0 {
            let b = msg.as_bytes();
            let k = b.len().min(err_len - 1);
            std::ptr::copy_nonoverlapping(b.as_ptr(), err as *mut u8, k);
            *err.add(k) = 0;
        }
    };
    if ll.is_null() || stage.is_null() || out.is_null() || out_len.is_null() { return -1; }
    if n > 0 && (indices.is_null() || sizes.is_null() || payloads.is_null()) { return -1; }
    let ll = match unsafe { CStr::from_ptr(ll) }.to_str() { Ok(s) => s, Err(_) => { set_err("ll is not utf-8"); return -1; } };
    let st = match unsafe { CStr::from_ptr(stage) }.to_str() {
        Ok("vertex") => Stage::Vertex, Ok("fragment") => Stage::Fragment, Ok("kernel") => Stage::Kernel,
        _ => { set_err("stage must be vertex|fragment|kernel"); return -1; }
    };
    let mut values: Vec<(u32, Vec<u8>)> = Vec::with_capacity(n);
    for i in 0..n {
        let idx = unsafe { *indices.add(i) };
        let len = unsafe { *sizes.add(i) } as usize;
        let ptr = unsafe { *payloads.add(i) };
        if ptr.is_null() { set_err("null payload"); return -1; }
        values.push((idx, unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec()));
    }
    let specialized = match metal2vulkan::specialize_air_function_constants(ll, &values) {
        Ok(v) => v,
        Err(e) => { set_err(&format!("AIR specialization: {e}")); return -1; }
    };
    let refl = match metal2vulkan::reflect_sanitized(specialized.as_ref(), st, metal2vulkan::passes::TransformOptions::default()) {
        Ok(r) => r,
        Err(e) => { set_err(&e); return -1; }
    };
    let json = match serde_json::to_vec(&refl) { Ok(v) => v, Err(e) => { set_err(&e.to_string()); return -1; } };
    let mut b = json.into_boxed_slice();
    unsafe { *out = b.as_mut_ptr(); *out_len = b.len(); }
    std::mem::forget(b);
    0
}) }

mod buffer_addresses;
mod storage_offset;
mod wide_loads;
mod align_guard;
mod table_ubo;
mod g2_inline;
mod linearize;
mod uniform_cbuf;

// Pipeline-local GL optimization. The caller identifies the Metal slot from AIR;
// failure leaves its already compiled physical-address pipeline available.
#[no_mangle]
pub unsafe extern "C" fn nvmtl_promote_gl_uniform(
    data: *const u8, len: usize, binding: u32, limit: u32,
    out: *mut *mut u8, out_len: *mut usize, extent: *mut u32,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    if data.is_null() || out.is_null() || out_len.is_null() || extent.is_null() { return -1; }
    *out = std::ptr::null_mut(); *out_len = 0; *extent = 0;
    match uniform_cbuf::promote(std::slice::from_raw_parts(data, len), binding, limit) {
        Ok((v, size)) => {
            let mut b = v.into_boxed_slice();
            *out = b.as_mut_ptr(); *out_len = b.len(); *extent = size;
            std::mem::forget(b); 0
        }
        Err(e) => {
            if !err.is_null() && err_len > 0 {
                let n = e.len().min(err_len - 1);
                std::ptr::copy_nonoverlapping(e.as_ptr(), err.cast(), n); *err.add(n) = 0;
            }
            -1
        }
    }
}) }

#[cfg(test)]
mod gl_translation_tests {
    use super::*;
    use spirv_tools::val::Validator;

    #[test]
    fn minecraft_uniform_and_sampler_shaders_validate_through_address_lowering() {
        for ll in [
            include_str!("../../translator/tests/fixtures/gl/ivec3_uniform_through_float_gep.ll"),
            include_str!("../../translator/tests/fixtures/gl/sampler2d_param_chosen_by_constant.ll"),
        ] {
            let spv = translate_one(ll, Stage::Vertex).expect("GL vertex shader translates");
            let lowered = buffer_addresses::lower(&spv).expect("buffer-address lowering");
            let uniform = table_ubo::convert(&lowered).expect("dynamic uniform address table");
            for bytes in [&spv, &lowered, &uniform] {
                let words: Vec<u32> = bytes.chunks_exact(4).map(|w| u32::from_le_bytes(w.try_into().unwrap())).collect();
                let mut options = spirv_tools::val::ValidatorOptions::default();
                options.scalar_block_layout = true;
                spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))
                    .validate(&words, Some(options)).expect("GL shader remains valid Vulkan 1.2 SPIR-V");
            }
        }
    }
}

#[cfg(test)]
mod storage_caps_tests {
    use super::*;
    use spirv_tools::val::Validator;
    #[test] #[ignore] fn corpus_formatless_storage_images() {
        use std::collections::BTreeMap;
        let check=|b:&[u8]|->Result<(),String>{ let w:Vec<u32>=b.chunks_exact(4).map(|w|u32::from_le_bytes(w.try_into().unwrap())).collect();
            spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(&w,None).map_err(|e|e.to_string()) };
        let mut files:Vec<_>=std::fs::read_dir("/Library/GPUBundles/nvmtl/aircache").unwrap().filter_map(|e|e.ok()).map(|e|e.path()).collect(); files.sort();
        let t0=std::time::Instant::now();
        let mut nostex=0; let (mut units,mut same,mut differ_ok,mut differ_bad,mut differ_wasbad,mut refused,mut rescued,mut both_err)=(0,0,0,0,0,0,0,0);
        let mut why:BTreeMap<String,(u32,String)>=BTreeMap::new();
        for f in files.iter().step_by(4) {
            if t0.elapsed().as_secs()>480 { println!("STOPPED EARLY at the 480 s cap"); break; }
            let ll=match std::fs::read_to_string(f){Ok(s)=>s,Err(_)=>continue};
            for (tag,st) in [("!air.vertex =",Stage::Vertex),("!air.fragment =",Stage::Fragment),("!air.kernel =",Stage::Kernel)] {
                if !ll.contains(tag) { continue; }
                units+=1;
                let old=metal2vulkan::translate_native_no_retry(&ll,st);
                let Some(o)=formatless_options(&ll,st,3) else { nostex+=1; continue; };
                let new=metal2vulkan::translate_native_no_retry_with_options(&ll,st,o);
                match (old,new) {
                    (Err(_),Err(_))=>both_err+=1,
                    (Err(_),Ok(_))=>rescued+=1,
                    (Ok(_),Err(e))=>{ refused+=1; let k:String=e.chars().filter(|c|!c.is_ascii_digit()).take(120).collect();
                        let v=why.entry(k).or_insert((0,f.file_name().unwrap().to_string_lossy().into())); v.0+=1; }
                    (Ok(a),Ok(b))=>{ if a==b { same+=1; } else { match (check(&a).is_ok(),check(&b)) {
                        (_,Ok(()))=>differ_ok+=1, (false,Err(_))=>differ_wasbad+=1,
                        (true,Err(e))=>{ differ_bad+=1; let k:String=format!("INVALID: {}",e.chars().filter(|c|!c.is_ascii_digit()).take(110).collect::<String>());
                            let v=why.entry(k).or_insert((0,f.file_name().unwrap().to_string_lossy().into())); v.0+=1; } } } }
                }
            }
        }
        println!("FORMATLESS stride 4: units {units}  no-float-storage-image(untouched) {nostex}  byte-identical {same}  differ+valid {differ_ok}  differ+NOW-INVALID {differ_bad}  differ+was-already-invalid {differ_wasbad}  refused->fallback {refused}  rescued {rescued}  both-err {both_err}  in {} s",t0.elapsed().as_secs());
        for (k,(n,f)) in &why { println!("  {n:5}  {k}   e.g. {f}"); }
        assert_eq!(differ_bad,0,"the formatless state turned a VALID module INVALID");
    }
}
#[no_mangle]
pub unsafe extern "C" fn nvmtl_lower_buffer_addresses(
    data: *const u8, len: usize, out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    if data.is_null() || out.is_null() || out_len.is_null() { return -1; }
    match buffer_addresses::lower(std::slice::from_raw_parts(data,len)) {
        Ok(v) => { let mut b=v.into_boxed_slice(); *out=b.as_mut_ptr(); *out_len=b.len(); std::mem::forget(b); 0 }
        Err(e) => { if !err.is_null() && err_len>0 { let n=e.len().min(err_len-1); std::ptr::copy_nonoverlapping(e.as_ptr(),err.cast(),n); *err.add(n)=0; } -1 }
    }
}) }
#[no_mangle]
pub unsafe extern "C" fn nvmtl_table_to_uniform(
    data: *const u8, len: usize, out: *mut *mut u8, out_len: *mut usize,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    if data.is_null() || out.is_null() || out_len.is_null() { return -1; }
    match table_ubo::convert(std::slice::from_raw_parts(data,len)) {
        Ok(v) => { let mut b=v.into_boxed_slice(); *out=b.as_mut_ptr(); *out_len=b.len(); std::mem::forget(b); 0 }
        Err(e) => { if !err.is_null() && err_len>0 { let n=e.len().min(err_len-1); std::ptr::copy_nonoverlapping(e.as_ptr(),err.cast(),n); *err.add(n)=0; } -1 }
    }
}) }
#[no_mangle]
pub unsafe extern "C" fn nvmtl_lower_buffer_addresses_ex(
    data: *const u8, len: usize, flags: u32, out: *mut *mut u8, out_len: *mut usize, info: *mut u32,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    if data.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let r = buffer_addresses::lower(std::slice::from_raw_parts(data,len))
        .and_then(|v| if flags & 2 != 0 { table_ubo::convert(&v) } else { Ok(v) })
        .and_then(|v| align_guard::guard(&v, flags & 1 != 0));
    match r {
        Ok((v, rep)) => {
            if !info.is_null() { *info = rep.mask; *info.add(1) = rep.req; *info.add(2) = rep.untraceable as u32; *info.add(3) = rep.accesses; }
            let mut b=v.into_boxed_slice(); *out=b.as_mut_ptr(); *out_len=b.len(); std::mem::forget(b); 0
        }
        Err(e) => { if !err.is_null() && err_len>0 { let n=e.len().min(err_len-1); std::ptr::copy_nonoverlapping(e.as_ptr(),err.cast(),n); *err.add(n)=0; } -1 }
    }
}) }
#[no_mangle]
pub unsafe extern "C" fn nvmtl_lower_buffer_addresses_g2(
    data: *const u8, len: usize, flags: u32, mask: u32, out: *mut *mut u8, out_len: *mut usize, info: *mut u32,
    err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    if data.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let mut eligible = 0u32;
    let r = buffer_addresses::lower(std::slice::from_raw_parts(data,len))
        .and_then(|v| if flags & 2 != 0 { table_ubo::convert(&v) } else { Ok(v) })
        .and_then(|v| g2_inline::apply(&v, if flags & 4 != 0 { mask } else { 0 }).map(|(v, e)| { eligible = e; v }))
        .and_then(|v| align_guard::guard(&v, flags & 1 != 0));
    match r {
        Ok((v, rep)) => {
            if !info.is_null() { *info = rep.mask; *info.add(1) = rep.req; *info.add(2) = rep.untraceable as u32; *info.add(3) = rep.accesses; *info.add(4) = eligible; }
            let mut b=v.into_boxed_slice(); *out=b.as_mut_ptr(); *out_len=b.len(); std::mem::forget(b); 0
        }
        Err(e) => { if !err.is_null() && err_len>0 { let n=e.len().min(err_len-1); std::ptr::copy_nonoverlapping(e.as_ptr(),err.cast(),n); *err.add(n)=0; } -1 }
    }
}) }
#[no_mangle]
pub unsafe extern "C" fn nvmtl_translate_samplers(
    ll:*const c_char, stage:*const c_char, json:*const c_char,
    out:*mut *mut u8, out_len:*mut usize, err:*mut c_char, err_len:usize,
)->i32 { guarded!(-1, err, err_len, {
    // Reflection, storage-image options and emission inspect the same
    // specialized AIR. Share their parses for this call, as translate_one does.
    let result=metal2vulkan::with_parse_cache(|| (|| -> Result<Vec<u8>,String> {
        if ll.is_null()||stage.is_null()||json.is_null()||out.is_null()||out_len.is_null(){return Err("null sampler argument".into())}
        let ll=CStr::from_ptr(ll).to_str().map_err(|e|e.to_string())?;
        let st=match CStr::from_ptr(stage).to_bytes(){b"vertex"=>Stage::Vertex,b"fragment"=>Stage::Fragment,b"kernel"=>Stage::Kernel,_=>return Err("bad stage".into())};
        let j:serde_json::Value=serde_json::from_str(CStr::from_ptr(json).to_str().map_err(|e|e.to_string())?).map_err(|e|e.to_string())?;
        let constants:std::collections::BTreeMap<u32,Vec<u8>>=serde_json::from_value(j["constants"].clone()).map_err(|e|e.to_string())?;
        let values:Vec<_>=constants.into_iter().collect();
        let specialized=metal2vulkan::specialize_air_function_constants(ll,&values)?;
        let ll=specialized.as_ref();
        let reflection=metal2vulkan::reflect_sanitized(ll,st,metal2vulkan::passes::TransformOptions::default())?;
        let states:std::collections::BTreeMap<u32,metal2vulkan::reflect::RuntimeSamplerState>=serde_json::from_value(j["samplers"].clone()).map_err(|e|e.to_string())?;
        let mut opts=formatless_options(ll,st,CAPS.load(Ordering::Relaxed)).unwrap_or_default();
        let a8=j["a8_targets"].as_u64().unwrap_or(0) as u32;   // Metal A8Unorm colour attachments, bit per location
        opts=opts.with_a8_render_targets(a8);
        // Vertex amplification: the pipeline's render pass runs this many views (VK_KHR_multiview); the shader's view
        // index reads the Vulkan view index. 0 or 1 keeps the single-view translation (a view index reads constant 0).
        let amp=j["vertex_amplification"].as_u64().unwrap_or(0).min(32) as u32;
        if amp>1 { opts.vertex_amplification_count=amp; }
        let mut used=0;
        for (idx,state) in states {
            if reflection.bindings.iter().any(|b| {
                b.kind == metal2vulkan::reflect::ResourceKind::Sampler
                    && idx.checked_sub(b.metal_index).is_some_and(|element|
                        element < b.descriptor.as_ref().map_or(1, |descriptor| descriptor.count))
            }) {
                opts=opts.with_runtime_sampler(idx,state)?;used+=1;
            }
        }
        if used==0 && a8==0 && amp<=1{return translate_one(ll,st)}
        let opts=apply_tg(opts);
        translate_with_pointer_retry(ll, |ll| {
            metal2vulkan::translate_native_no_retry_constructed_with_options(ll,st,opts)
        })
    })());
    match result {
        Ok(bytes)=>{let mut b=bytes.into_boxed_slice();*out=b.as_mut_ptr();*out_len=b.len();std::mem::forget(b);0}
        Err(e)=>{if !err.is_null()&&err_len>0{let n=e.len().min(err_len-1);std::ptr::copy_nonoverlapping(e.as_ptr(),err.cast(),n);*err.add(n)=0;}-1}
    }
}) }
// The k7-diagnostic fixtures (GPUPass.ll, named-*.spv) are not in the repository. The tests that read them are #[ignore]d and
// take the directory from NVMTL_K7_FIXTURES (run them with `cargo test -- --ignored`). A path written as a shell variable inside
// a Rust string is never expanded, so every run of those tests ended in NotFound.
#[cfg(test)]
fn k7_fixture(file: &str) -> std::path::PathBuf {
    let dir = std::env::var("NVMTL_K7_FIXTURES").unwrap_or_else(|_| panic!("NVMTL_K7_FIXTURES is not set: it names the directory holding {file}"));
    std::path::PathBuf::from(dir).join(file)
}

#[cfg(test)]
mod sampler_array_state_tests {
    use super::*;

    #[test]
    fn specialization_keeps_the_selected_array_elements_state() {
        let ll = std::ffi::CString::new(include_str!(
            "../../translator/tests/fixtures/gl/sampler_array_chosen_by_constant.ll"
        )).unwrap();
        let stage = std::ffi::CString::new("vertex").unwrap();
        let state = serde_json::json!({
            "min_filter":"Nearest", "mag_filter":"Nearest", "mip_filter":"None",
            "address_mode_s":"ClampToEdge", "address_mode_t":"ClampToEdge", "address_mode_r":"ClampToEdge",
            "coordinates":"Pixel", "compare_function":"None", "max_anisotropy":1,
            "lod_min_clamp":0.0, "lod_max_clamp":0.0, "border_color":"TransparentBlack",
            "reduction":"WeightedAverage", "lod_bias":0.0
        });
        // The shader selects array element 1; reflection names the range at
        // base index 0. Filtering only for exact base equality dropped this state.
        let json = std::ffi::CString::new(serde_json::json!({
            "samplers":{"1":state}, "constants":{}
        }).to_string()).unwrap();
        let (mut output, mut len) = (std::ptr::null_mut(), 0);
        let mut error = [0 as c_char; 2048];
        let rc = unsafe { nvmtl_translate_samplers(ll.as_ptr(), stage.as_ptr(), json.as_ptr(),
            &mut output, &mut len, error.as_mut_ptr(), error.len()) };
        assert_eq!(rc, 0, "{}", unsafe { CStr::from_ptr(error.as_ptr()) }.to_string_lossy());
        let bytes = unsafe { std::slice::from_raw_parts(output, len) }.to_vec();
        nvmtl_translate_free(output, len);
        let module = rspirv::dr::load_bytes(&bytes).expect("load SPIR-V");
        let operations: Vec<_> = module.functions.iter().flat_map(|f| &f.blocks)
            .flat_map(|b| &b.instructions).map(|i| i.class.opcode).collect();
        assert!(operations.contains(&rspirv::spirv::Op::ImageFetch));
        assert!(!operations.contains(&rspirv::spirv::Op::ImageSampleExplicitLod));
    }
}
#[cfg(test)]
mod pixel_sampler_checks {
 use super::*;
 use spirv_tools::val::Validator;
 #[test]
 #[ignore = "needs the k7-diagnostic fixtures; set NVMTL_K7_FIXTURES"]
 fn compositor_pixel_sampler_spirv_validates() {
  let ll=std::fs::read_to_string(k7_fixture("GPUPass.ll")).unwrap();
  let ll=std::ffi::CString::new(ll).unwrap();let stage=std::ffi::CString::new("fragment").unwrap();
  for filter in ["Nearest","Linear"] { for gamma in [0u8,4] {
   let state=serde_json::json!({"min_filter":filter,"mag_filter":filter,"mip_filter":"None","address_mode_s":"ClampToEdge","address_mode_t":"ClampToEdge","address_mode_r":"ClampToEdge","coordinates":"Pixel","compare_function":"None","max_anisotropy":1,"lod_min_clamp":0.0,"lod_max_clamp":1000.0,"border_color":"TransparentBlack","reduction":"WeightedAverage","lod_bias":0.0});
   let j=serde_json::json!({"samplers":{"0":state,"14":state},"constants":{"0":[gamma,0,0,0],"1":[0,0,0,0]}});
   let j=std::ffi::CString::new(j.to_string()).unwrap();let(mut out,mut len)=(std::ptr::null_mut(),0);let mut err=[0i8;2048];
   let rc=unsafe {nvmtl_translate_samplers(ll.as_ptr(),stage.as_ptr(),j.as_ptr(),&mut out,&mut len,err.as_mut_ptr(),err.len())};
   assert_eq!(rc,0,"{}",unsafe{CStr::from_ptr(err.as_ptr())}.to_string_lossy());
   let bytes=unsafe{std::slice::from_raw_parts(out,len)};
   let words:Vec<u32>=bytes.chunks_exact(4).map(|c|u32::from_le_bytes(c.try_into().unwrap())).collect();
   spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(&words,None).unwrap();
   nvmtl_translate_free(out,len);
   println!("PASS compositor {filter} gamma={gamma}: Vulkan 1.2 SPIR-V valid; unused bound sampler filtered");
  }}
 }
}
#[cfg(test)]
mod ca_named_checks {
 use crate::k7_fixture;
 use spirv_tools::val::Validator;
 #[test]
 #[ignore = "needs the k7-diagnostic fixtures; set NVMTL_K7_FIXTURES"]
 fn ca_named_modules_validate() {
  for name in ["fixed_vert_lpf_spc","fixed_frag_lpf_cpf"] {
   let b=std::fs::read(k7_fixture(&format!("named-{name}.spv"))).unwrap();
   let w:Vec<u32>=b.chunks_exact(4).map(|c|u32::from_le_bytes(c.try_into().unwrap())).collect();
   spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(&w,None).unwrap();
   println!("PASS CoreAnimation {name}: named scalar/vector specialization validates");
  }
 }
}

#[cfg(test)]
mod threadgroup_configuration_tests {
    use super::*;
    use std::sync::{Arc, Barrier};

    #[test]
    fn simultaneous_translations_keep_independent_lengths() {
        nvmtl_translate_set_threadgroup_lengths(std::ptr::null(), 0);
        let rendezvous = Arc::new(Barrier::new(3));
        let handles = [64u32, 8720].map(|bytes| {
            let rendezvous = Arc::clone(&rendezvous);
            std::thread::spawn(move || {
                nvmtl_translate_set_threadgroup_lengths(&bytes, 1);
                rendezvous.wait();
                let actual = threadgroup_lengths();
                rendezvous.wait();
                assert_eq!(actual, vec![(0, bytes)]);
                nvmtl_translate_set_threadgroup_lengths(std::ptr::null(), 0);
                assert!(threadgroup_lengths().is_empty());
            })
        });
        rendezvous.wait();
        let main_lengths = threadgroup_lengths();
        rendezvous.wait();
        for handle in handles { handle.join().expect("worker configuration"); }
        assert!(main_lengths.is_empty());
    }

    // A kernel that binds a sampler takes the sampler path, which used to drop the threadgroup lengths: the Workgroup
    // array kept its 512-element default, so a kernel asking for 16384 bytes of float4 (VideoToolbox's scaler) got half.
    const SAMPLER_AND_THREADGROUP_KERNEL: &str = r#"
target triple = "spirv-unknown-vulkan1.2"

define void @k(ptr addrspace(1) %texture, ptr addrspace(2) %sampler, ptr addrspace(3) %temp, ptr addrspace(1) %out, i32 %i) {
entry:
  %sample = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %texture, ptr addrspace(2) %sampler, <2 x float> zeroinitializer, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %color = extractvalue { <4 x float>, i8 } %sample, 0
  %idx = zext i32 %i to i64
  %slot = getelementptr inbounds <4 x float>, ptr addrspace(3) %temp, i64 %idx
  store <4 x float> %color, ptr addrspace(3) %slot, align 16
  %back = load <4 x float>, ptr addrspace(3) %slot, align 16
  store <4 x float> %back, ptr addrspace(1) %out, align 16
  ret void
}

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

!air.kernel = !{!0}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"texture"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"sampler"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"temp"}
!6 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!7 = !{i32 4, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
"#;

    fn workgroup_array_elements_after_sampler_translation(tg_bytes: Option<u32>) -> u32 {
        match tg_bytes {
            Some(bytes) => nvmtl_translate_set_threadgroup_lengths(&bytes, 1),
            None => nvmtl_translate_set_threadgroup_lengths(std::ptr::null(), 0),
        }
        let ll = std::ffi::CString::new(SAMPLER_AND_THREADGROUP_KERNEL).unwrap();
        let stage = std::ffi::CString::new("kernel").unwrap();
        let state = serde_json::json!({"min_filter":"Nearest","mag_filter":"Nearest","mip_filter":"None","address_mode_s":"ClampToEdge","address_mode_t":"ClampToEdge","address_mode_r":"ClampToEdge","coordinates":"Normalized","compare_function":"None","max_anisotropy":1,"lod_min_clamp":0.0,"lod_max_clamp":1000.0,"border_color":"TransparentBlack","reduction":"WeightedAverage","lod_bias":0.0});
        let json = std::ffi::CString::new(serde_json::json!({"samplers":{"0":state},"constants":{}}).to_string()).unwrap();
        let (mut out, mut len) = (std::ptr::null_mut(), 0usize);
        let mut err = [0 as c_char; 2048];
        let rc = unsafe { nvmtl_translate_samplers(ll.as_ptr(), stage.as_ptr(), json.as_ptr(), &mut out, &mut len, err.as_mut_ptr(), err.len()) };
        nvmtl_translate_set_threadgroup_lengths(std::ptr::null(), 0);
        assert_eq!(rc, 0, "{}", unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy());
        let spv = unsafe { std::slice::from_raw_parts(out, len) }.to_vec();
        nvmtl_translate_free(out, len);
        let module = rspirv::dr::load_bytes(&spv).expect("load spv");
        let constants: std::collections::HashMap<u32, u32> = module.types_global_values.iter()
            .filter(|i| i.class.opcode == rspirv::spirv::Op::Constant)
            .filter_map(|i| match (i.result_id, i.operands.first()) {
                (Some(id), Some(rspirv::dr::Operand::LiteralBit32(v))) => Some((id, *v)),
                _ => None,
            }).collect();
        // the Workgroup variable's pointee array, found through the variable rather than by "the only array"
        let workgroup_pointee = module.types_global_values.iter().find_map(|i| {
            (i.class.opcode == rspirv::spirv::Op::Variable
                && i.operands.first() == Some(&rspirv::dr::Operand::StorageClass(rspirv::spirv::StorageClass::Workgroup)))
                .then(|| i.result_type)
        }).flatten().expect("a Workgroup variable");
        let array = module.types_global_values.iter().find(|i| i.result_id == Some(workgroup_pointee))
            .and_then(|ptr| match ptr.operands.get(1) { Some(rspirv::dr::Operand::IdRef(t)) => Some(*t), _ => None })
            .expect("the pointer's pointee");
        let length_id = module.types_global_values.iter().find(|i| i.result_id == Some(array))
            .and_then(|a| match a.operands.get(1) { Some(rspirv::dr::Operand::IdRef(c)) => Some(*c), _ => None })
            .expect("an array type");
        constants[&length_id]
    }

    #[test]
    fn sampler_specialization_keeps_the_threadgroup_length() {
        assert_eq!(workgroup_array_elements_after_sampler_translation(None), 512, "no length: the default");
        assert_eq!(workgroup_array_elements_after_sampler_translation(Some(16384)), 1024, "16384 bytes of float4");
        assert_eq!(workgroup_array_elements_after_sampler_translation(Some(4096)), 256, "4096 bytes of float4");
    }
}

#[cfg(test)]
mod stage_in_tests {
    use super::*;

    #[test]
    fn a_well_formed_stage_input_layout_is_accepted_and_applied_to_the_next_translation() {
        // one Float3 attribute at offset 0 of buffer 1, which steps by thread x with a 12-byte stride
        let words = [1u32, 0, 1, 0, 30, 1, 1, 12, 5, 1];
        assert_eq!(nvmtl_translate_set_kernel_stage_in(words.as_ptr(), words.len() as u32), 1);
        let o = apply_tg(Default::default());
        let (attribute, layout) = o.kernel_stage_in.attribute(0).expect("attribute 0 is described");
        assert_eq!((attribute.buffer_index, attribute.offset), (1, 0));
        assert_eq!(layout.stride, 12);
        assert_eq!(nvmtl_translate_set_kernel_stage_in(std::ptr::null(), 0), 1);
        assert!(apply_tg(Default::default()).kernel_stage_in.is_empty(), "count 0 clears it");
    }

    #[test]
    fn a_truncated_or_unsupported_stage_input_layout_is_refused_and_leaves_nothing_set() {
        let truncated = [1u32, 0, 1, 0];
        assert_eq!(nvmtl_translate_set_kernel_stage_in(truncated.as_ptr(), 4), 0);
        let unsupported_format = [1u32, 0, 1, 0, 26, 0];
        assert_eq!(nvmtl_translate_set_kernel_stage_in(unsupported_format.as_ptr(), 6), 0);
        let indexed_step = [1u32, 0, 1, 0, 30, 1, 1, 12, 7, 1];
        assert_eq!(nvmtl_translate_set_kernel_stage_in(indexed_step.as_ptr(), 10), 0);
        assert!(apply_tg(Default::default()).kernel_stage_in.is_empty());
    }
}

#[cfg(test)]
mod vertex_amplification_tests {
    use super::*;
    use spirv_tools::val::Validator;

    const VERT: &str = r#"
source_filename = "synth_vertex_amplification_id"
target datalayout = "e-p:64:64:64"
target triple = "air64-apple-macosx14.0.0"

define <4 x float> @vert(i16 %amp) local_unnamed_addr #0 {
  %wide = zext i16 %amp to i32
  %f = uitofp i32 %wide to float
  %v = insertelement <4 x float> zeroinitializer, float %f, i64 0
  ret <4 x float> %v
}

attributes #0 = { nounwind }

!air.vertex = !{!0}
!0 = !{ptr @vert, !1, !3}
!1 = !{!2}
!2 = !{i32 0, !"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!3 = !{!4}
!4 = !{i32 0, !"air.amplification_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"amp"}
"#;

    fn words(b: &[u8]) -> Vec<u32> { b.chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect() }
    // true when the module declares OpCapability MultiView (4439) and decorates a variable BuiltIn ViewIndex (4440)
    fn multiview(w: &[u32]) -> (bool, bool) {
        let (mut cap, mut view) = (false, false);
        let mut i = 5;
        while i < w.len() {
            let (op, len) = (w[i] & 0xffff, (w[i] >> 16) as usize);
            if len == 0 || i + len > w.len() { break; }
            if op == 17 && len == 2 && w[i + 1] == 4439 { cap = true; }
            if op == 71 && len >= 4 && w[i + 2] == 11 && w[i + 3] == 4440 { view = true; }
            i += len;
        }
        (cap, view)
    }
    fn run(json: serde_json::Value) -> Vec<u32> {
        let ll = std::ffi::CString::new(VERT).unwrap();
        let stage = std::ffi::CString::new("vertex").unwrap();
        let j = std::ffi::CString::new(json.to_string()).unwrap();
        let (mut out, mut len) = (std::ptr::null_mut(), 0usize);
        let mut err = [0i8; 2048];
        let rc = unsafe { nvmtl_translate_samplers(ll.as_ptr(), stage.as_ptr(), j.as_ptr(), &mut out, &mut len, err.as_mut_ptr(), err.len()) };
        assert_eq!(rc, 0, "{}", unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy());
        let w = words(unsafe { std::slice::from_raw_parts(out, len) });
        nvmtl_translate_free(out, len);
        w
    }

    #[test]
    fn a_pipeline_that_amplifies_gets_a_multiview_shader_and_one_that_does_not_keeps_constant_zero() {
        let plain = run(serde_json::json!({"samplers": {}, "constants": {}}));
        assert_eq!(multiview(&plain), (false, false), "an ordinary pipeline's shader must not use the view index");
        let one = run(serde_json::json!({"samplers": {}, "constants": {}, "vertex_amplification": 1}));
        assert_eq!(multiview(&one), (false, false), "count 1 is the ordinary shader");
        let two = run(serde_json::json!({"samplers": {}, "constants": {}, "vertex_amplification": 2}));
        assert_eq!(multiview(&two), (true, true), "count 2 must declare MultiView and read the ViewIndex builtin");
        spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(&two, None).expect("the amplified module validates");
    }
}

// A tile function (implicit imageblock access) as AIR text for a compute kernel over the colour attachments, one threadgroup per
// tile of tile_w x tile_h pixels. The returned text is what the ordinary translation entry points take; free it with
// nvmtl_translate_free (len bytes). The attachments appear as read_write textures at metal index 120 + attachment.
#[no_mangle]
pub unsafe extern "C" fn nvmtl_tile_rewrite(
    ll: *const c_char, tile_w: u32, tile_h: u32, samples: u32,
    out: *mut *mut u8, out_len: *mut usize, err: *mut c_char, err_len: usize,
) -> i32 { guarded!(-1, err, err_len, {
    let result = (|| -> Result<String, String> {
        if ll.is_null() || out.is_null() || out_len.is_null() { return Err("null tile argument".into()) }
        if tile_w == 0 || tile_h == 0 || tile_w > 1024 || tile_h > 1024 { return Err(format!("tile {tile_w}x{tile_h} is outside 1..1024")) }
        let ll = CStr::from_ptr(ll).to_str().map_err(|e| e.to_string())?;
        if !matches!(samples, 1 | 2 | 4 | 8) { return Err(format!("{samples} samples is not a Metal sample count")) }
        metal2vulkan::rewrite_tile_kernel(ll, [tile_w, tile_h], samples)
    })();
    match result {
        Ok(text) => { let mut b = text.into_bytes().into_boxed_slice(); *out = b.as_mut_ptr(); *out_len = b.len(); std::mem::forget(b); 0 }
        Err(e) => { if !err.is_null() && err_len > 0 { let n = e.len().min(err_len - 1); std::ptr::copy_nonoverlapping(e.as_ptr(), err.cast(), n); *err.add(n) = 0; } -1 }
    }
}) }

#[cfg(test)]
mod tile_function_constant_tests {
    use super::*;
    use spirv_tools::val::Validator;

    // a tile function with a function constant, in the sanitized shape (AIR from Apple's compiler, pointers opaque)
    const TILE_FC: &str = r#"
%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }
@_ZL5boost = internal unnamed_addr addrspace(2) global i8 undef, align 1
@_Z5boost.MTL_FC_INIT_0_b = linkonce_odr hidden local_unnamed_addr addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
define void @tile_fc(%"struct.metal::_imageblock_base" %0, <2 x i16> noundef %1) local_unnamed_addr #0 {
  %3 = tail call fast <4 x half> @air.load.implicit_imageblock.v4f16(i32 0, <2 x i16> %1, i32 0, i16 0) #4
  %4 = load i8, ptr addrspace(2) @_ZL5boost, align 1, !range !27
  %5 = icmp eq i8 %4, 0
  %6 = extractelement <4 x half> %3, i64 0
  %7 = fadd fast half %6, 0xH3800
  %8 = insertelement <4 x half> %3, half %7, i64 0
  %9 = select i1 %5, <4 x half> %3, <4 x half> %8
  tail call void @air.store.implicit_imageblock.v4f16(<4 x half> %9, i32 0, <2 x i16> %1, i32 0, i16 0) #5
  ret void
}
declare <4 x half> @air.load.implicit_imageblock.v4f16(i32, <2 x i16>, i32, i16) local_unnamed_addr #1
declare void @air.store.implicit_imageblock.v4f16(<4 x half>, i32, <2 x i16>, i32, i16) local_unnamed_addr #2
define internal void @_GLOBAL__sub_I_fc.metal() #3 section "air.static_init" {
  %1 = load i8, ptr addrspace(2) @_Z5boost.MTL_FC_INIT_0_b, align 1, !range !27
  store i8 %1, ptr addrspace(2) @_ZL5boost, align 1
  ret void
}
!air.kernel = !{!9}
!air.function_constants = !{!18}
!9 = !{ptr @tile_fc, !10, !11}
!10 = !{}
!11 = !{!12, !14}
!12 = !{i32 0, !"air.imageblock", !"implicit", !"air.struct_type_info", !13, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Px, layout_implicit>", !"air.arg_name", !"ib"}
!13 = !{i32 0, i32 8, i32 0, !"half4", !"c", !"air.render_target", i32 0}
!14 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
!18 = !{ptr addrspace(2) @_Z5boost.MTL_FC_INIT_0_b, !"bool", !"boost", i32 0}
!27 = !{i8 0, i8 2}
"#;

    fn words(b: &[u8]) -> Vec<u32> { b.chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect() }
    fn translate(text: &str, constant: Option<u8>) -> Result<Vec<u32>, String> {
        let ll = std::ffi::CString::new(text).unwrap(); let stage = std::ffi::CString::new("kernel").unwrap();
        let (idx, size, pay) = ([0u32], [1u32], [constant.unwrap_or(0)]); let payloads = [pay.as_ptr()];
        let (mut out, mut len) = (std::ptr::null_mut(), 0usize); let mut err = [0i8; 2048];
        let n = usize::from(constant.is_some());
        let rc = nvmtl_translate_fc(ll.as_ptr(), stage.as_ptr(), idx.as_ptr(), size.as_ptr(), payloads.as_ptr(), n, &mut out, &mut len, err.as_mut_ptr(), err.len());
        if rc != 0 { return Err(unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy().into_owned()); }
        let w = words(unsafe { std::slice::from_raw_parts(out, len) }); nvmtl_translate_free(out, len); Ok(w)
    }

    #[test]
    fn a_tile_function_with_a_function_constant_specializes_after_the_rewrite() {
        let text = metal2vulkan::rewrite_tile_kernel(TILE_FC, [32, 32], 1).expect("the rewrite keeps the function constant machinery intact");
        assert!(text.contains("@_Z5boost.MTL_FC_INIT_0_b") && text.contains("!air.function_constants"), "the constants survive the rewrite:\n{text}");
        let (on, off) = (translate(&text, Some(1)).expect("boost = true"), translate(&text, Some(0)).expect("boost = false"));
        for m in [&on, &off] { spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(m, None).expect("valid"); }
        assert_ne!(on, off, "the two constant values must give two different kernels");
    }
}


#[no_mangle]
pub unsafe extern "C" fn nvmtl_rebase_storage16(
    data: *const u8, len: usize, out: *mut *mut u8, out_len: *mut usize, mask: *mut u32,
) -> i32 {
    if data.is_null() || out.is_null() || out_len.is_null() || mask.is_null() {
        return -1;
    }
    // No error buffer here: a panic in the rewrite returns -1 (the caller keeps the unrebased module) instead of
    // unwinding into the plugin.
    let rebased = std::panic::catch_unwind(|| storage_offset::rebase(std::slice::from_raw_parts(data, len)));
    let Ok(rebased) = rebased else { return -1 };
    match rebased {
        Ok(Some((res, bindings))) => {
            let mut bytes = res.into_boxed_slice();
            *out = bytes.as_mut_ptr();
            *out_len = bytes.len();
            *mask = bindings;
            std::mem::forget(bytes);
            0
        }
        Ok(None) => 1,
        Err(_) => -1,
    }
}
// No Rust source under translator/ may hold a path that begins with the shell variable HOME followed by a slash: Rust does not
// expand it, and a test reading such a path can only fail. The literal is assembled here so this file does not match itself.
#[cfg(test)]
mod no_unexpanded_home {
 fn needle() -> String { format!("{}HOME/", '$') }
 fn has_hit(text: &str) -> bool { text.contains(&needle()) }
 fn walk(dir: &std::path::Path, hits: &mut Vec<String>) {
  for e in std::fs::read_dir(dir).unwrap() {
   let p = e.unwrap().path();
   if p.is_dir() { if p.file_name().map_or(false, |n| n != "target" && n != ".git") { walk(&p, hits); } }
   else if p.extension().map_or(false, |x| x == "rs") {
    if let Ok(t) = std::fs::read_to_string(&p) { if has_hit(&t) { hits.push(p.display().to_string()); } }
   }
  }
 }
 #[test] fn the_scan_finds_a_planted_literal() {
  assert!(has_hit(&format!("read(\"{}HOME/x/y.ll\")", '$')), "the scan must see a planted hit");
  assert!(!has_hit("std::env::var(\"HOME\")"), "an env lookup is not a hit");
 }
 #[test] fn no_rust_source_under_translator_holds_it() {
  let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).parent().unwrap();
  let mut hits = Vec::new(); walk(root, &mut hits);
  assert!(hits.is_empty(), "unexpanded HOME path in: {hits:?}");
 }
}
#[cfg(test)]
mod large_stack_tests {
    use super::*;

    // Each frame holds 4 KB the optimiser cannot drop; 2,000 of them is 8 MB, far over a 512 KB thread stack.
    #[inline(never)]
    fn deep(n: u32) -> u32 {
        let pad = [n as u8; 4096];
        let pad = std::hint::black_box(pad);
        if n == 0 { pad[0] as u32 } else { deep(n - 1) + pad[7] as u32 * 0 + 1 }
    }

    #[test]
    fn recursion_that_overflows_a_small_stack_runs_on_the_translation_stack() {
        let r = std::thread::Builder::new().stack_size(512 << 10)
            .spawn(|| on_large_stack(TRANSLATE_STACK_BYTES, || deep(2000)))
            .unwrap().join().expect("the caller thread must survive");
        assert_eq!(r, Ok(2000));
    }

    #[test]
    fn a_panic_in_the_translator_comes_back_as_an_error() {
        let r: Result<(), String> = on_large_stack(TRANSLATE_STACK_BYTES, || panic!("shape the parser did not expect"));
        let e = r.unwrap_err();
        assert!(e.contains("the translator panicked") && e.contains("shape the parser did not expect"), "{e}");
    }

    #[test]
    fn settings_made_on_the_caller_thread_reach_the_translation_thread() {
        let lens = [64u32, 8720];
        nvmtl_translate_set_threadgroup_lengths(lens.as_ptr(), 2);
        nvmtl_translate_set_raster_sample_count(4);
        let seen = on_large_stack(1 << 20, || (threadgroup_lengths(), RSC.with(|c| c.get()))).unwrap();
        nvmtl_translate_set_threadgroup_lengths(std::ptr::null(), 0);
        nvmtl_translate_set_raster_sample_count(0);
        assert_eq!(seen, (vec![(0, 64), (1, 8720)], 4));
    }
}
#[cfg(test)]
mod ffi_guard_tests {
    use super::*;

    extern "C" fn forced_panic(err: *mut c_char, err_len: usize) -> i32 { guarded!(-1, err, err_len, { panic!("forced for the test") }) }
    extern "C" fn no_panic(err: *mut c_char, err_len: usize) -> i32 { guarded!(-1, err, err_len, { 0 }) }

    fn text(buf: &[c_char]) -> String { unsafe { CStr::from_ptr(buf.as_ptr()) }.to_string_lossy().into_owned() }

    #[test]
    fn a_panic_in_an_export_returns_failure_with_a_message() {
        let mut err = [0 as c_char; 256];
        assert_eq!(forced_panic(err.as_mut_ptr(), err.len()), -1);
        assert_eq!(text(&err), "translator panic: forced for the test");
        // the control: a body that does not panic is returned untouched and writes no message
        let mut quiet = [0 as c_char; 16];
        assert_eq!(no_panic(quiet.as_mut_ptr(), quiet.len()), 0);
        assert_eq!(text(&quiet), "");
    }

    #[test]
    fn a_panic_clears_the_settings_the_next_call_would_inherit() {
        nvmtl_translate_set_raster_sample_count(8);
        let lens = [5u32, 6];
        nvmtl_translate_set_threadgroup_lengths(lens.as_ptr(), 2);
        let mut err = [0 as c_char; 64];
        forced_panic(err.as_mut_ptr(), err.len());
        assert_eq!(RSC.with(|c| c.get()), 0);
        assert!(threadgroup_lengths().is_empty());
    }

    #[test]
    fn junk_input_returns_a_status_and_never_aborts() {
        let mut err = [0 as c_char; 256];
        let (mut out, mut len) = (std::ptr::null_mut::<u8>(), 0usize);
        for junk in ["", "define", "\u{0}garbage ; ModuleID = '", "%%%%\n!!!!"] {
            let ll = std::ffi::CString::new(junk.replace('\u{0}', "")).unwrap();
            let stage = std::ffi::CString::new("fragment").unwrap();
            let rc = nvmtl_translate(ll.as_ptr(), stage.as_ptr(), &mut out, &mut len, err.as_mut_ptr(), err.len());
            assert!(rc == 0 || rc == -1, "translate returned {rc}");
            if rc == 0 { nvmtl_translate_free(out, len); }
        }
    }
}
