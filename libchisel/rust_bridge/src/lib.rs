use std::ffi::CStr;
use std::fs::File;
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::raw::{c_char, c_int, c_void};
use std::borrow::Cow;
use std::panic;
use std::sync::OnceLock;

use ogg::OggReadError;
use optivorbis::remuxer::ogg_to_ogg::{RemuxError, Settings};
use optivorbis::{
    OggToOgg, Remuxer, VorbisCommentFieldsAction, VorbisOptimizer, VorbisOptimizerError, VorbisOptimizerSettings,
    VorbisVendorStringAction
};

// -5: I/O error; -6: the input's Ogg pages or Vorbis stream are damaged; -7: a valid Vorbis feature OptiVorbis can't rewrite
const IO_ERROR: c_int = -5;
const DAMAGED: c_int = -6;
const UNSUPPORTED: c_int = -7;

fn remux_error_code(error: &RemuxError) -> c_int {
    match error {
        // a page cut short reads as an unexpected end of file; other read errors are the disk's
        RemuxError::OggError(OggReadError::ReadError(e)) if e.kind() != io::ErrorKind::UnexpectedEof => IO_ERROR,
        RemuxError::OggError(_) => DAMAGED,
        RemuxError::OptimizerError(VorbisOptimizerError::UnsupportedFloorType(_))
        | RemuxError::OptimizerError(VorbisOptimizerError::IncompatibleVorbisVersion(_))
        | RemuxError::UnsupportedStreamMultiplexing => UNSUPPORTED,
        RemuxError::OptimizerError(_) | RemuxError::NoVorbisStreamFound => DAMAGED,
        _ => IO_ERROR
    }
}

#[no_mangle]
pub extern "C" fn chisel_optimize_vorbis(
    input_path: *const c_char,
    output_path: *const c_char,
    keep_comments: c_int
) -> c_int {
    // catch unwinding panics from optivorbis to prevent c++ abi corruption
    let result = panic::catch_unwind(|| {
        if input_path.is_null() || output_path.is_null() { return -1; }

        let input_c = unsafe { CStr::from_ptr(input_path) };
        let output_c = unsafe { CStr::from_ptr(output_path) };

        let input_str = match input_c.to_str() {
            Ok(s) => s,
            Err(_) => return -2,
        };
        let output_str = match output_c.to_str() {
            Ok(s) => s,
            Err(_) => return -2,
        };

        let mut input_file = match File::open(input_str) {
            Ok(f) => f,
            Err(_) => return -3,
        };

        let mut output_file = match File::create(output_str) {
            Ok(f) => f,
            Err(_) => return -4,
        };

        // keep the stream's serial instead of a random one, so the same input always gives the same output
        let mut page_header = [0u8; 18];
        if input_file.read_exact(&mut page_header).is_err() || input_file.seek(SeekFrom::Start(0)).is_err() {
            return -3;
        }
        let serial = u32::from_le_bytes([page_header[14], page_header[15], page_header[16], page_header[17]]);
        let remuxer_settings = Settings {
            randomize_stream_serials: false,
            first_stream_serial_offset: serial,
            ..Default::default()
        };

        // keep the vendor string as it is: by default optivorbis appends its own tag to it
        let mut optimizer_settings = VorbisOptimizerSettings::default();
        optimizer_settings.vendor_string_action = VorbisVendorStringAction::Copy;
        // without metadata the comments go, pictures included: chisel puts those back afterwards
        optimizer_settings.comment_fields_action =
            if keep_comments != 0 { VorbisCommentFieldsAction::Copy } else { VorbisCommentFieldsAction::Delete };
        let remuxer = OggToOgg::new(remuxer_settings, optimizer_settings);

        match remuxer.remux(&mut input_file, &mut output_file) {
            Ok(_) => 0,
            Err(e) => remux_error_code(&e)
        }
    });

    match result {
        Ok(code) => code,
        Err(_) => -99, // fatal rust panic
    }
}

/// A Vorbis stream handed over packet by packet, for containers other than Ogg.
pub struct VorbisStream {
    optimizer: VorbisOptimizer<'static>,
    packet: Vec<u8>,
}

fn packet_settings() -> &'static VorbisOptimizerSettings {
    static SETTINGS: OnceLock<VorbisOptimizerSettings> = OnceLock::new();
    SETTINGS.get_or_init(|| {
        let mut settings = VorbisOptimizerSettings::default();
        settings.vendor_string_action = VorbisVendorStringAction::Copy;
        settings.comment_fields_action = VorbisCommentFieldsAction::Copy;
        settings
    })
}

unsafe fn packet_bytes<'a>(data: *const u8, len: usize) -> &'a [u8] {
    if data.is_null() || len == 0 { &[] } else { std::slice::from_raw_parts(data, len) }
}

// null when it isn't a Vorbis identification header
#[no_mangle]
pub extern "C" fn chisel_vorbis_open(identification: *const u8, len: usize) -> *mut VorbisStream {
    let header = unsafe { packet_bytes(identification, len) };
    match panic::catch_unwind(|| VorbisOptimizer::new(packet_settings(), header)) {
        Ok(Ok(optimizer)) => Box::into_raw(Box::new(VorbisStream { optimizer, packet: Vec::new() })),
        _ => std::ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn chisel_vorbis_close(stream: *mut VorbisStream) {
    if !stream.is_null() { drop(unsafe { Box::from_raw(stream) }); }
}

// first pass, from the comment header on: 1 audio, 0 a header or a packet decoders skip, -1 not valid
#[no_mangle]
pub extern "C" fn chisel_vorbis_analyze(stream: *mut VorbisStream, data: *const u8, len: usize) -> c_int {
    if stream.is_null() { return -1; }
    let result = panic::catch_unwind(panic::AssertUnwindSafe(|| {
        let stream = unsafe { &mut *stream };
        stream.optimizer.analyze_packet(unsafe { packet_bytes(data, len) })
    }));
    match result {
        Ok(Ok(block)) => block.is_some() as c_int,
        _ => -1,
    }
}

// second pass, the same packets from the identification header on: 1 and the new packet, good until the next call,
// 0 a packet decoders skip, -1 it can't be done
#[no_mangle]
pub extern "C" fn chisel_vorbis_optimize(
    stream: *mut VorbisStream,
    data: *const u8,
    len: usize,
    out: *mut *const u8,
    out_len: *mut usize
) -> c_int {
    if stream.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let result = panic::catch_unwind(panic::AssertUnwindSafe(|| {
        let stream = unsafe { &mut *stream };
        let packet = Cow::Borrowed(unsafe { packet_bytes(data, len) });
        match stream.optimizer.optimize_packet(packet) {
            Ok(Some((packet, _))) => {
                stream.packet = packet.into_owned();
                unsafe {
                    *out = stream.packet.as_ptr();
                    *out_len = stream.packet.len();
                }
                1
            }
            Ok(None) => 0,
            Err(_) => -1,
        }
    }));
    result.unwrap_or(-1)
}

type StopRequested = extern "C" fn(*mut c_void) -> c_int;

// fails at the encoder's next write once the caller wants to stop
struct StoppableWriter {
    bytes: Vec<u8>,
    stop: Option<StopRequested>,
    context: *mut c_void,
}

impl Write for StoppableWriter {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        if self.stop.is_some_and(|stop| stop(self.context) != 0) {
            return Err(io::Error::other("stopped"));
        }
        self.bytes.extend_from_slice(data);
        Ok(data.len())
    }

    fn flush(&mut self) -> io::Result<()> { Ok(()) }
}

// lastpng: 0 written, -1 bad arguments, -2 the encoder refused the image or was stopped, -3 it panicked
#[no_mangle]
pub extern "C" fn chisel_lastpng_encode(
    pixels: *const u8,
    len: usize,
    width: u32,
    height: u32,
    color: c_int,
    depth: c_int,
    preserve_color_space: c_int,
    stop: Option<StopRequested>,
    stop_context: *mut c_void,
    out: *mut *mut u8,
    out_len: *mut usize
) -> c_int {
    use lastpng::{BitDepth, ColorType, Encoder, EncoderOptions, Level, PixelFormat, PixelLayout};

    if pixels.is_null() || out.is_null() || out_len.is_null() { return -1; }
    let color = match color {
        0 => ColorType::Grayscale,
        2 => ColorType::Rgb,
        4 => ColorType::GrayscaleAlpha,
        6 => ColorType::Rgba,
        _ => return -1,
    };
    let depth = match depth {
        8 => BitDepth::Eight,
        16 => BitDepth::Sixteen,
        _ => return -1,
    };
    let input = unsafe { std::slice::from_raw_parts(pixels, len) };
    let result = panic::catch_unwind(|| -> Result<Vec<u8>, Box<dyn std::error::Error>> {
        let options = EncoderOptions {
            level: Level::MaxEffort,
            preserve_color_space: preserve_color_space != 0,
            // colors under alpha 0 are part of the image chisel keeps
            exact: true,
        };
        let format = PixelFormat::new(color, depth, PixelLayout::Packed);
        let encoder = Encoder::from_buffer(width, height, format, input, options)?;
        let mut png = StoppableWriter { bytes: Vec::new(), stop, context: stop_context };
        encoder.write_png(&mut png)?;
        Ok(png.bytes)
    });
    match result {
        Ok(Ok(png)) => {
            let png = png.into_boxed_slice();
            unsafe {
                *out_len = png.len();
                *out = Box::into_raw(png) as *mut u8;
            }
            0
        }
        Ok(Err(_)) => -2,
        Err(_) => -3,
    }
}

#[no_mangle]
pub extern "C" fn chisel_lastpng_free(data: *mut u8, len: usize) {
    if data.is_null() { return; }
    unsafe { drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len))); }
}
