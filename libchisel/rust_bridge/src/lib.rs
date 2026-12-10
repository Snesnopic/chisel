use std::ffi::CStr;
use std::fs::File;
use std::io::{self, Read, Seek, SeekFrom};
use std::os::raw::{c_char, c_int};
use std::panic;

use ogg::OggReadError;
use optivorbis::remuxer::ogg_to_ogg::{RemuxError, Settings};
use optivorbis::{
    OggToOgg, Remuxer, VorbisCommentFieldsAction, VorbisOptimizerError, VorbisOptimizerSettings, VorbisVendorStringAction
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