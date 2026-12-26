use base64::Engine;
use crc32fast::Hasher as Crc32;
use flate2::write::ZlibEncoder;
use flate2::Compression;
use serde::{Deserialize, Serialize};
use std::fs;
use std::io::Write;
use std::path::Path;

#[derive(Debug, Clone)]
pub struct RgbImage {
    pub width: u32,
    pub height: u32,
    /// Tightly packed top-to-bottom RGB24 pixels (width * height * 3 bytes).
    pub rgb: Vec<u8>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct VisualCheckResult {
    pub frame_index: u32,
    pub retail_mean_luma: f64,
    pub opti_mean_luma: f64,
    pub mean_abs_luma_diff: f64,
    pub pct_pixels_diff_gt20: f64,
    pub retail_looks_blank: bool,
    pub opti_looks_blank: bool,
    pub anomaly_detected: bool,
    pub note: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub retail_thumb_png_name: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub opti_thumb_png_name: Option<String>,
}

/// Minimal zero-dep 24-bit / 32-bit uncompressed Windows BMP reader (matches bench/hook's shot_*.bmp).
pub fn read_bmp(path: &Path) -> Result<RgbImage, String> {
    let data = fs::read(path).map_err(|e| format!("Failed reading {}: {}", path.display(), e))?;
    if data.len() < 54 || &data[0..2] != b"BM" {
        return Err(format!("Not a valid BMP file: {}", path.display()));
    }
    let pixel_offset = u32::from_le_bytes([data[10], data[11], data[12], data[13]]) as usize;
    let width = i32::from_le_bytes([data[18], data[19], data[20], data[21]]);
    let raw_height = i32::from_le_bytes([data[22], data[23], data[24], data[25]]);
    let bpp = u16::from_le_bytes([data[28], data[29]]);
    let compression = u32::from_le_bytes([data[30], data[31], data[32], data[33]]);

    if width <= 0 || raw_height == 0 || (bpp != 24 && bpp != 32) || (compression != 0 && compression != 3) {
        return Err(format!(
            "Unsupported BMP layout ({}x{} bpp={} comp={})",
            width, raw_height, bpp, compression
        ));
    }

    let w = width as usize;
    let h = raw_height.unsigned_abs() as usize;
    let top_down = raw_height < 0;
    let bytes_per_px = (bpp / 8) as usize;
    let stride = (w * bytes_per_px + 3) & !3;

    if pixel_offset + stride * h > data.len() {
        return Err("Truncated BMP pixel data".to_string());
    }

    let mut rgb = vec![0u8; w * h * 3];
    for y in 0..h {
        let src_row = if top_down { y } else { h - 1 - y };
        let row_start = pixel_offset + src_row * stride;
        let dst_row_start = y * w * 3;
        for x in 0..w {
            let sp = row_start + x * bytes_per_px;
            let dp = dst_row_start + x * 3;
            // BMP stores BGR(A)
            rgb[dp] = data[sp + 2];
            rgb[dp + 1] = data[sp + 1];
            rgb[dp + 2] = data[sp];
        }
    }

    Ok(RgbImage {
        width: w as u32,
        height: h as u32,
        rgb,
    })
}

/// Box-filter downscale to target width (preserving aspect ratio) for crisp compact thumbnails.
pub fn downscale_rgb(img: &RgbImage, target_w: u32) -> RgbImage {
    if img.width <= target_w || target_w == 0 {
        return img.clone();
    }
    let nw = target_w;
    let nh = ((img.height as u64 * nw as u64) / img.width as u64).max(1) as u32;
    let mut out = vec![0u8; (nw * nh * 3) as usize];
    let sw = img.width as usize;
    let sh = img.height as usize;

    for y in 0..nh as usize {
        let y0 = (y * sh) / nh as usize;
        let y1 = (((y + 1) * sh) / nh as usize).max(y0 + 1).min(sh);
        for x in 0..nw as usize {
            let x0 = (x * sw) / nw as usize;
            let x1 = (((x + 1) * sw) / nw as usize).max(x0 + 1).min(sw);
            let mut r = 0u32;
            let mut g = 0u32;
            let mut b = 0u32;
            let mut cnt = 0u32;
            for sy in y0..y1 {
                let row = sy * sw * 3;
                for sx in x0..x1 {
                    let i = row + sx * 3;
                    r += img.rgb[i] as u32;
                    g += img.rgb[i + 1] as u32;
                    b += img.rgb[i + 2] as u32;
                    cnt += 1;
                }
            }
            let dp = (y * nw as usize + x) * 3;
            out[dp] = (r / cnt) as u8;
            out[dp + 1] = (g / cnt) as u8;
            out[dp + 2] = (b / cnt) as u8;
        }
    }

    RgbImage {
        width: nw,
        height: nh,
        rgb: out,
    }
}

fn image_luma_stats(img: &RgbImage) -> (f64, f64) {
    let n = (img.width as usize) * (img.height as usize);
    if n == 0 {
        return (0.0, 0.0);
    }
    let mut sum = 0.0f64;
    let mut sum_sq = 0.0f64;
    for chunk in img.rgb.chunks_exact(3) {
        let y = 0.299 * (chunk[0] as f64) + 0.587 * (chunk[1] as f64) + 0.114 * (chunk[2] as f64);
        sum += y;
        sum_sq += y * y;
    }
    let mean = sum / n as f64;
    let var = (sum_sq / n as f64 - mean * mean).max(0.0);
    (mean, var.sqrt())
}

/// Compare two captured frames (downscaled to 320px wide to ignore 1px subpixel jitter & smoke noise).
pub fn compare_frames(frame_index: u32, retail: &RgbImage, opti: &RgbImage) -> VisualCheckResult {
    let r_small = downscale_rgb(retail, 320);
    let o_small = downscale_rgb(opti, 320);

    let (r_mean, r_std) = image_luma_stats(&r_small);
    let (o_mean, o_std) = image_luma_stats(&o_small);
    let retail_looks_blank = r_mean < 4.0 || r_std < 2.0;
    let opti_looks_blank = o_mean < 4.0 || o_std < 2.0;

    let mut mean_abs_diff = 0.0;
    let mut pct_gt20 = 0.0;

    if r_small.width == o_small.width && r_small.height == o_small.height && !r_small.rgb.is_empty() {
        let n = (r_small.width as usize) * (r_small.height as usize);
        let mut sum_diff = 0.0f64;
        let mut gt20 = 0usize;
        for (rc, oc) in r_small.rgb.chunks_exact(3).zip(o_small.rgb.chunks_exact(3)) {
            let ry = 0.299 * (rc[0] as f64) + 0.587 * (rc[1] as f64) + 0.114 * (rc[2] as f64);
            let oy = 0.299 * (oc[0] as f64) + 0.587 * (oc[1] as f64) + 0.114 * (oc[2] as f64);
            let d = (ry - oy).abs();
            sum_diff += d;
            if d > 20.0 {
                gt20 += 1;
            }
        }
        mean_abs_diff = sum_diff / n as f64;
        pct_gt20 = 100.0 * (gt20 as f64) / (n as f64);
    }

    // Generous thresholds because live battle demos have minor particle/smoke/AF differences;
    // catches black screens, broken culling, missing terrain, or huge exposure shifts.
    let mut reasons = Vec::new();
    if opti_looks_blank && !retail_looks_blank {
        reasons.push("Opti frame appears blank/black".to_string());
    } else if retail_looks_blank && !opti_looks_blank {
        reasons.push("Retail frame appears blank/black".to_string());
    }
    if mean_abs_diff > 28.0 || pct_gt20 > 35.0 {
        reasons.push(format!(
            "Large structural/luma divergence (mean_diff={:.1}, >20px={:.1}%)",
            mean_abs_diff, pct_gt20
        ));
    }

    let anomaly_detected = !reasons.is_empty();
    let note = if reasons.is_empty() {
        "OK (matches retail)".to_string()
    } else {
        reasons.join("; ")
    };

    VisualCheckResult {
        frame_index,
        retail_mean_luma: (r_mean * 10.0).round() / 10.0,
        opti_mean_luma: (o_mean * 10.0).round() / 10.0,
        mean_abs_luma_diff: (mean_abs_diff * 10.0).round() / 10.0,
        pct_pixels_diff_gt20: (pct_gt20 * 10.0).round() / 10.0,
        retail_looks_blank,
        opti_looks_blank,
        anomaly_detected,
        note,
        retail_thumb_png_name: None,
        opti_thumb_png_name: None,
    }
}

/// Pure-Rust minimal RGB24 PNG encoder using `flate2` + `crc32fast` (zero external image crate bloat).
pub fn encode_png(img: &RgbImage) -> Result<Vec<u8>, String> {
    let mut out = Vec::with_capacity((img.width * img.height * 2) as usize);
    out.extend_from_slice(&[137, 80, 78, 71, 13, 10, 26, 10]);

    // IHDR
    let mut ihdr = Vec::with_capacity(13);
    ihdr.extend_from_slice(&img.width.to_be_bytes());
    ihdr.extend_from_slice(&img.height.to_be_bytes());
    ihdr.push(8); // bit depth
    ihdr.push(2); // color type: Truecolor RGB
    ihdr.push(0); // compression
    ihdr.push(0); // filter
    ihdr.push(0); // interlace
    write_png_chunk(&mut out, b"IHDR", &ihdr);

    // IDAT (filter type 1 = Sub gives much better compression on game screenshots)
    let row_bytes = (img.width as usize) * 3;
    let mut encoder = ZlibEncoder::new(Vec::new(), Compression::default());
    let mut filtered = vec![0u8; row_bytes + 1];
    for y in 0..img.height as usize {
        let src = &img.rgb[y * row_bytes..(y + 1) * row_bytes];
        filtered[0] = 1; // Sub filter
        for i in 0..row_bytes {
            let left = if i >= 3 { src[i - 3] } else { 0 };
            filtered[i + 1] = src[i].wrapping_sub(left);
        }
        encoder
            .write_all(&filtered)
            .map_err(|e| format!("PNG deflate error: {}", e))?;
    }
    let idat = encoder
        .finish()
        .map_err(|e| format!("PNG deflate finish error: {}", e))?;
    write_png_chunk(&mut out, b"IDAT", &idat);
    write_png_chunk(&mut out, b"IEND", &[]);
    Ok(out)
}

fn write_png_chunk(out: &mut Vec<u8>, chunk_type: &[u8; 4], data: &[u8]) {
    out.extend_from_slice(&(data.len() as u32).to_be_bytes());
    out.extend_from_slice(chunk_type);
    out.extend_from_slice(data);
    let mut crc = Crc32::new();
    crc.update(chunk_type);
    crc.update(data);
    out.extend_from_slice(&crc.finalize().to_be_bytes());
}

pub fn png_to_data_uri(png_bytes: &[u8]) -> String {
    format!(
        "data:image/png;base64,{}",
        base64::engine::general_purpose::STANDARD.encode(png_bytes)
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn compare_detects_blank_opti_and_encodes_png() {
        let mut grad = vec![0u8; 64 * 36 * 3];
        for y in 0..36 {
            for x in 0..64 {
                let i = (y * 64 + x) * 3;
                grad[i] = (x * 4) as u8;
                grad[i + 1] = (y * 6) as u8;
                grad[i + 2] = 100;
            }
        }
        let retail = RgbImage { width: 64, height: 36, rgb: grad.clone() };
        let opti_ok = RgbImage { width: 64, height: 36, rgb: grad };
        let opti_black = RgbImage { width: 64, height: 36, rgb: vec![0u8; 64 * 36 * 3] };

        let ok = compare_frames(150, &retail, &opti_ok);
        assert!(!ok.anomaly_detected);
        assert!(ok.mean_abs_luma_diff < 0.5);

        let bad = compare_frames(150, &retail, &opti_black);
        assert!(bad.anomaly_detected);
        assert!(bad.opti_looks_blank);

        let png = encode_png(&retail).expect("png encode");
        assert_eq!(&png[0..8], &[137, 80, 78, 71, 13, 10, 26, 10]);
    }
}
