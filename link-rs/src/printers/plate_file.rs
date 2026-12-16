//! A plate's file from its native Orca package (a .gcode.3mf), as PlateFile.cpp and ZipArchive.cpp.

use super::{md5_hex, PrinterFile};
use crate::json::{parse, J};
use bytes::Bytes;
use std::io::{Cursor, Read, Write};
use zip::ZipArchive;

pub type Archive = ZipArchive<Cursor<Bytes>>;

pub fn open(package: Bytes) -> Result<Archive, String> {
    ZipArchive::new(Cursor::new(package)).map_err(|error| format!("Cannot read the printer plate archive: {error}"))
}

pub fn members(archive: &Archive) -> Vec<String> {
    archive.file_names().filter_map(|name| name.ok().map(|name| name.to_string())).collect()
}

/// A member's bytes, read into memory; nothing is extracted to the filesystem.
pub fn read(archive: &mut Archive, member: &str) -> Result<Vec<u8>, String> {
    let mut file = archive.by_name(member).map_err(|error| format!("Cannot read {member}: {error}"))?;
    let mut bytes = Vec::new();
    file.read_to_end(&mut bytes).map_err(|error| format!("Cannot read {member}: {error}"))?;
    Ok(bytes)
}

/// The archive without the members under directory, entries copied as they are compressed so
/// G-code, checksums and metadata stay intact.
pub fn without_directory(archive: &mut Archive, directory: &str) -> Result<Vec<u8>, String> {
    let mut writer = zip::ZipWriter::new(Cursor::new(Vec::new()));
    for index in 0..archive.len() {
        let file = archive.by_index_raw(index).map_err(|_| "Cannot copy a printer plate archive member.")?;
        let name = file.name().map(|name| name.replace('\\', "/")).unwrap_or_default();
        if name.split('/').filter(|part| !part.is_empty()).any(|part| part == directory) {
            continue;
        }
        writer.raw_copy_file(file).map_err(|_| "Cannot copy a printer plate archive member.")?;
    }
    let mut output = writer.finish().map_err(|_| "Cannot finalize the printer plate archive.")?;
    output.flush().ok();
    Ok(output.into_inner())
}

/// The bed type a native plate package was sliced for, from Orca's project settings in it.
fn package_bed_type(archive: &mut Archive) -> String {
    if archive.index_for_name("Metadata/project_settings.config").is_none() {
        return String::new();
    }
    let settings = read(archive, "Metadata/project_settings.config").unwrap_or_default();
    parse(&settings).at("curr_bed_type").text().to_string()
}

fn plate_gcode_path(archive: &Archive, native: bool) -> Result<String, String> {
    let matches: Vec<String> = members(archive)
        .into_iter()
        .filter(|name| {
            if native {
                name.strip_prefix("Metadata/plate_")
                    .and_then(|rest| rest.strip_suffix(".gcode"))
                    .is_some_and(|digits| !digits.is_empty() && digits.chars().all(|c| c.is_ascii_digit()))
            } else {
                name.ends_with(".gcode")
            }
        })
        .collect();
    if matches.len() != 1 {
        return Err("The selected plate archive must contain one G-code file.".into());
    }
    Ok(matches.into_iter().next().unwrap())
}

/// The file to send for one plate: the package itself, without its Objects directory, for
/// printers that take it (native), otherwise its plain G-code. name is the package's file name;
/// the file's name keeps it, ending in .gcode when not native, with characters other than
/// letters, digits, dot, underscore and hyphen replaced. bed_type, when empty, comes from the
/// package's project settings. Errs for a package without exactly one G-code file, or an empty one.
pub fn plate_file(package: Bytes, name: &str, native: bool, bed_type: &str) -> Result<PrinterFile, String> {
    let mut archive = open(package)?;
    let gcode_path = plate_gcode_path(&archive, native)?;
    let gcode = read(&mut archive, &gcode_path)?;
    if gcode.is_empty() {
        return Err("The sliced plate is empty.".into());
    }
    let mut filename = name.to_string();
    if !native {
        // .gcode.3mf -> .gcode
        for _ in 0..4 {
            filename.pop();
        }
    }
    let filename: String =
        filename.chars().map(|c| if c.is_ascii_alphanumeric() || "._-".contains(c) { c } else { '_' }).collect();
    let md5 = md5_hex(&gcode);
    let bed_type = if bed_type.is_empty() { package_bed_type(&mut archive) } else { bed_type.to_string() };
    let data = if native { Bytes::from(without_directory(&mut archive, "Objects")?) } else { Bytes::from(gcode) };
    Ok(PrinterFile {
        data,
        filename,
        bed_type,
        gcode_path: if native { gcode_path } else { String::new() },
        gcode_md5: md5,
        job_token: String::new(),
    })
}
