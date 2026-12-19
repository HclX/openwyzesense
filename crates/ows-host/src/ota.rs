//! Sensor OTA updates through our gateway (docs/design/ota.md, `firmware/common/ota.h`), the host's side: what
//! `tools/host_link.py --ota` does (`ota_batch`), as a state machine without I/O, so a program with its own read loop
//! (wyzesense2mqtt-rs) drives it, and [`run`] for a blocking [`Link`].
//!
//! The host stages an offer for each sensor (`OWS_SUB_OTA_OFFER`: its MAC, or `********` for any sensor with these
//! builds' board, and the board ID, version, and each slot image's size and CRC); a sensor takes it within 5 minutes
//! of a short press of its button (GW_FLAG_OTA on); then the gateway asks for blocks (`OWS_SUB_OTA_NEED`), the host
//! sends them (`OWS_SUB_OTA_DATA`, 32 bytes each), and the sensor reports (`OWS_SUB_OTA_DONE`). At most 8 sensors
//! have an offer staged at a time; the next one is offered as one finishes.
//!
//! ```ignore
//! let mut ota = Ota::new(builds, Targets::Macs(vec![*b"77A8C793"]), Duration::from_secs(360), Instant::now())?;
//! for pkt in ota.start() { send(pkt) }
//! loop {  // each packet from the gateway (to_host):
//!     let step = ota.handle(&packet, Instant::now());
//!     for pkt in step.send { send(pkt) }
//!     for ev in step.events { show(ev) }
//!     if ota.finished(Instant::now()) { break }
//! }
//! send(ota.cancel());
//! ```

use std::collections::{BTreeMap, VecDeque};
use std::time::{Duration, Instant};

use crate::host::{
    self, ByteLink, Link, Packet, OWS_SUB_OTA_DATA, OWS_SUB_OTA_DONE, OWS_SUB_OTA_NEED, OWS_SUB_OTA_OFFER,
};
use crate::Error;

/// A slot image (tools/slot_image.py): a 256-byte header, then the code linked for slot A or B.
pub const MAGIC: u32 = 0x4953_574F; // "OWSI"
pub const OFFSET: usize = 0x100;
pub const SLOT_BASES: [u32; 2] = [0x01000, 0x0F000];
pub const SLOT_SIZE: usize = 0xE000;
pub const PAGE_SIZE: usize = 0x1000;
pub const CAP_RELOC: u8 = 0x01;
pub const CAP_DELTA: u8 = 0x02;
pub const CAPS_DEFAULT: u8 = CAP_RELOC | CAP_DELTA;
pub const RELOC_BASE: u32 = 0x8000_0000;
pub const RELOC_BMAP_LEN: usize = 128;
pub const DELTA_BASE: u32 = 0xC000_0000;
pub const DELTA_TAG_MASK: u32 = 0xC000_0000;
pub const DELTA_CRC_MASK: u32 = 0x3FFF;
pub const DELTA_MAX_LEN: usize = 0x10000;
pub const DELTA_MODE_RAW: u8 = 0x00;
pub const DELTA_MODE_RELOC_SPARSE: u8 = 0x01;
pub const DELTA_MODE_PATCH: u8 = 0x02;
pub const DELTA_MODE_END: u8 = 0xFF;
const HOST_REFUSED: u8 = 0xE0;
const CHUNK: usize = 32;
const IN_FLIGHT: usize = 8;
pub const ANY: [u8; 8] = *b"********";

/// What a sensor reported (OTA_DONE_STATUS).
pub fn status_text(st: u8) -> &'static str {
    match st {
        0 => "ok",
        1 => "bad CRC",
        2 => "refused",
        3 => "gave up (no blocks)",
        4 => "flash failed",
        5 => "deferred (battery low)",
        _ => "unknown status",
    }
}

fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

/// The slot an image's reset vector is linked for.
fn infer_slot(reset: u32, image_len: usize) -> Option<usize> {
    if reset & 1 == 0 {
        return None;
    }
    let entry = reset & !1;
    SLOT_BASES.iter().position(|&base| {
        let start = base + OFFSET as u32;
        entry >= start && (entry as u64) < (base as u64 + SLOT_SIZE as u64).min(start as u64 + image_len as u64)
    })
}

/// The header fields: (board_id, version, size, crc).
pub fn header(img: &[u8]) -> (u32, u32, u32, u32) {
    (le32(img, 4), le32(img, 8), le32(img, 12), le32(img, 16))
}

/// Validate a single slot image (`slot` in `0..=1`), returning `(board_id, version, size, crc)`.
fn validate_slot_image(slot: usize, img: &[u8]) -> Result<(u32, u32, u32, u32), Error> {
    let bad = |m: String| Err(Error::Ota(m));
    if slot > 1 {
        return bad(format!("invalid slot index {slot}"));
    }
    let label = ['A', 'B'][slot];
    if img.len() < OFFSET + 8 {
        return bad(format!("slot {label} image is too short ({} bytes)", img.len()));
    }
    let (board_id, version, size, crc) = header(img);
    let hdr_slot = le32(img, 20);
    if le32(img, 0) != MAGIC {
        return bad(format!("slot {label} image lacks the OWSI header"));
    }
    if size < 8 || size as usize > SLOT_SIZE - OFFSET || img.len() != OFFSET + size as usize {
        return bad(format!("slot {label} image size mismatch (header {size}, actual {})", img.len() - OFFSET));
    }
    if crc32fast::hash(&img[OFFSET..]) != crc {
        return bad(format!("slot {label} image CRC-32 mismatch"));
    }
    if hdr_slot != slot as u32 && hdr_slot != 0xFFFF_FFFF {
        return bad(format!("slot {label} argument holds an image stamped for slot {hdr_slot}"));
    }
    let (sp, reset) = (le32(img, OFFSET), le32(img, OFFSET + 4));
    if !(0x2000_0001..=0x2000_5000).contains(&sp) || sp & 3 != 0 {
        return bad(format!("slot {label} image has an invalid initial SP {sp:#010x}"));
    }
    if infer_slot(reset, size as usize) != Some(slot) {
        return bad(format!("slot {label} image's reset vector {reset:#010x} is not linked for slot {label}"));
    }
    Ok((board_id, version, size, crc))
}

/// slot_image.validate_builds(): two images, for slot A and slot B, of one build (board ID, version), each whole
/// (size, CRC32) with a vector table linked for its slot.
pub fn validate_builds(builds: &[Vec<u8>; 2]) -> Result<(), Error> {
    let (b0, v0, ..) = validate_slot_image(0, &builds[0])?;
    let (b1, v1, ..) = validate_slot_image(1, &builds[1])?;
    if (b0, v0) != (b1, v1) {
        return Err(Error::Ota(format!(
            "slot A and B images disagree on (board ID, version): {:?} vs {:?}",
            (b0, v0),
            (b1, v1)
        )));
    }
    Ok(())
}

/// Per-page 128-byte (1,024-bit) word-relocation bitmaps derived on-the-fly from `[slot_a, slot_b]` (#183).
/// Bit `w` of `out[p]` is 1 iff 32-bit word `w` of page `p` (`p >= 1`) shifts by `+0x0000E000` in slot B.
pub fn compute_reloc_bitmaps(builds: &[Vec<u8>; 2]) -> Vec<[u8; RELOC_BMAP_LEN]> {
    let pages = builds[0].len().max(builds[1].len()).div_ceil(PAGE_SIZE);
    let mut out = vec![[0u8; RELOC_BMAP_LEN]; pages];
    let delta = SLOT_BASES[1].wrapping_sub(SLOT_BASES[0]);
    for (p, bmap) in out.iter_mut().enumerate().skip(1) {
        let start = p * PAGE_SIZE;
        if start >= builds[0].len() || start >= builds[1].len() {
            break;
        }
        let words = ((start + PAGE_SIZE).min(builds[0].len()) - start)
            .min((start + PAGE_SIZE).min(builds[1].len()) - start)
            / 4;
        for w in 0..words {
            let wa = le32(&builds[0], start + w * 4);
            let wb = le32(&builds[1], start + w * 4);
            if wb == wa.wrapping_add(delta) {
                bmap[w >> 3] |= 1u8 << (w & 7);
            }
        }
    }
    out
}

/// Pack a 128-byte relocation bitmap into its two-level sparse representation:
/// `16 B` L1 byte-presence mask (`bit i = 1` iff `bmap[i] != 0`) + `K` non-zero L2 bytes (`16..=144 B`).
pub fn pack_sparse_bmap(bmap: &[u8; RELOC_BMAP_LEN]) -> Vec<u8> {
    let mut l1 = [0u8; 16];
    let mut l2 = Vec::new();
    for (i, &b) in bmap.iter().enumerate() {
        if b != 0 {
            l1[i >> 3] |= 1u8 << (i & 7);
            l2.push(b);
        }
    }
    let mut out = Vec::with_capacity(16 + l2.len());
    out.extend_from_slice(&l1);
    out.extend_from_slice(&l2);
    out
}

fn shift_page_words(src: &[u8], bmap: &[u8; RELOC_BMAP_LEN], add_delta: u32) -> Vec<u8> {
    let mut out = src.to_vec();
    for w in 0..(out.len() / 4) {
        if (bmap[w >> 3] & (1u8 << (w & 7))) != 0 {
            let v = le32(&out, w * 4).wrapping_add(add_delta);
            out[w * 4..w * 4 + 4].copy_from_slice(&v.to_le_bytes());
        }
    }
    out
}

fn flush_literals(ops: &mut Vec<u8>, mut lits: &[u8]) {
    while !lits.is_empty() {
        let take = lits.len().min(128);
        ops.push((take - 1) as u8);
        ops.extend_from_slice(&lits[..take]);
        lits = &lits[take..];
    }
}

struct ActiveIndex<'a> {
    base: &'a [u8],
    limit: usize,
    head: Vec<u16>,
    prev: Vec<u16>,
}

impl<'a> ActiveIndex<'a> {
    const BUCKETS: usize = 1 << 15;

    fn new(base: &'a [u8]) -> Self {
        // Restrict COPY_ACTIVE sources strictly to `[OFFSET .. limit)`: `[0 .. OFFSET)` holds `slot_header_t`,
        // whose `confirmed` and `attempts` words are mutated in-place on live flash after boot.
        let limit = base.len().min(SLOT_SIZE);
        let mut head = vec![u16::MAX; Self::BUCKETS];
        let mut prev = vec![u16::MAX; limit];
        if limit >= OFFSET + 4 {
            for (pos, link) in prev.iter_mut().enumerate().take(limit - 3).skip(OFFSET).rev() {
                let h = Self::hash4(le32(base, pos));
                *link = head[h];
                head[h] = pos as u16;
            }
        }
        Self { base, limit, head, prev }
    }

    fn hash4(v: u32) -> usize {
        ((v.wrapping_mul(0x9E37_79B1)) >> 17) as usize
    }

    fn encode_page(&self, pre_page: &[u8]) -> Vec<u8> {
        let mut ops = Vec::new();
        let mut lit_start = 0usize;
        let mut cur = 0usize;
        while cur + 4 <= pre_page.len() && self.limit >= OFFSET + 4 {
            let max_copy = 131usize.min(pre_page.len() - cur);
            let h = Self::hash4(le32(pre_page, cur));
            let mut cand = self.head[h];
            let mut best_src = 0usize;
            let mut best_len = 0usize;
            let mut probes = 0usize;
            while cand != u16::MAX && probes < 64 {
                probes += 1;
                let src = cand as usize;
                cand = self.prev[src];
                let cap = max_copy.min(self.limit - src);
                if cap <= best_len || self.base[src + best_len] != pre_page[cur + best_len] {
                    continue;
                }
                let mut m = 0usize;
                while m < cap && self.base[src + m] == pre_page[cur + m] {
                    m += 1;
                }
                if m > best_len {
                    best_len = m;
                    best_src = src;
                    if best_len == max_copy {
                        break;
                    }
                }
            }
            // A 3-byte COPY_ACTIVE saves bytes at `>= 4` from a fresh boundary, or `>= 5` when splitting a literal.
            let min_useful = if cur == lit_start { 4 } else { 5 };
            if best_len >= min_useful {
                flush_literals(&mut ops, &pre_page[lit_start..cur]);
                ops.push(0x80 | ((best_len - 4) as u8));
                ops.extend_from_slice(&(best_src as u16).to_le_bytes());
                cur += best_len;
                lit_start = cur;
            } else {
                cur += 1;
            }
        }
        flush_literals(&mut ops, &pre_page[lit_start..]);
        ops
    }
}

/// Encode the whole-image `OTA_CAP_DELTA` stream (`p = 1..pages`, terminated by `0xFF`) for `target_slot` (`0` or `1`),
/// returning `(stream_bytes, progress_cap_bytes)`.
pub fn encode_delta_stream(
    target_builds: &[Vec<u8>; 2],
    reloc_bmaps: &[[u8; RELOC_BMAP_LEN]],
    target_slot: usize,
    active_base: Option<&[u8]>,
) -> (Vec<u8>, usize) {
    let target_img = &target_builds[target_slot];
    let pages = target_img.len().div_ceil(PAGE_SIZE);
    let span = SLOT_BASES[1].wrapping_sub(SLOT_BASES[0]);
    let sensor_delta = if target_slot == 1 { span } else { 0u32.wrapping_sub(span) };
    let inv_delta = 0u32.wrapping_sub(sensor_delta);
    let mut stream = Vec::new();

    let Some(base) = active_base else {
        for p in 1..pages {
            let bmap = reloc_bmaps.get(p).copied().unwrap_or([0u8; RELOC_BMAP_LEN]);
            stream.push(DELTA_MODE_RELOC_SPARSE);
            stream.extend_from_slice(&pack_sparse_bmap(&bmap));
        }
        stream.push(DELTA_MODE_END);
        debug_assert!(stream.len() < DELTA_MAX_LEN);
        return (stream, PAGE_SIZE.min(target_img.len()));
    };

    let index = ActiveIndex::new(base);
    let mut first_raw_page = None;
    for p in 1..pages {
        let start = p * PAGE_SIZE;
        let end = (start + PAGE_SIZE).min(target_img.len());
        let valid_len = end - start;
        let target_page = &target_img[start..end];
        let bmap = reloc_bmaps.get(p).copied().unwrap_or([0u8; RELOC_BMAP_LEN]);
        let sbmap = pack_sparse_bmap(&bmap);

        if end <= base.len() && shift_page_words(&base[start..end], &bmap, sensor_delta) == target_page {
            stream.push(DELTA_MODE_RELOC_SPARSE);
            stream.extend_from_slice(&sbmap);
            continue;
        }

        let pre_page = shift_page_words(target_page, &bmap, inv_delta);
        let ops = index.encode_page(&pre_page);
        if 1 + sbmap.len() + ops.len() + 16 <= valid_len {
            stream.push(DELTA_MODE_PATCH);
            stream.extend_from_slice(&sbmap);
            stream.extend_from_slice(&ops);
        } else {
            stream.push(DELTA_MODE_RAW);
            if first_raw_page.is_none() {
                first_raw_page = Some(p);
            }
        }
    }
    stream.push(DELTA_MODE_END);
    debug_assert!(stream.len() < DELTA_MAX_LEN);
    let progress_cap = first_raw_page.map_or(target_img.len(), |p| (p * PAGE_SIZE).min(target_img.len()));
    (stream, progress_cap)
}

#[derive(Clone)]
enum BaseEntry {
    Unique(Vec<u8>),
    Ambiguous,
}

/// Which sensors.
#[derive(Debug, Clone)]
pub enum Targets {
    /// These MACs (8 ASCII bytes each).
    Macs(Vec<[u8; 8]>),
    /// Any sensor of the builds' board that comes (`********`); `known`: the paired sensors, all of which have to
    /// report ok before it ends (else it runs to the timeout).
    Any { known: Vec<[u8; 8]> },
}

/// How one sensor's update ended.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Outcome {
    /// It reported: 0 ok, else [`status_text`].
    Done(u8),
    /// The gateway did not stage the offer (GW_FLAG_OTA off, or not our gateway).
    Refused,
    TimedOut,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Event {
    /// The offer for this MAC (or `********`) is staged: press the sensor's button briefly now.
    Staged([u8; 8]),
    Refused([u8; 8]),
    /// Bytes of a slot image sent so far.
    Progress {
        mac: [u8; 8],
        slot: u8,
        done: usize,
        total: usize,
    },
    Done {
        mac: [u8; 8],
        status: u8,
    },
}

/// What to do after a step: packets to send to the gateway (complete, host -> gateway), and what happened.
#[derive(Debug, Default)]
pub struct Step {
    pub send: Vec<Vec<u8>>,
    pub events: Vec<Event>,
}

pub struct Ota {
    builds: [Vec<u8>; 2],
    reloc_bmaps: Vec<[u8; RELOC_BMAP_LEN]>,
    offer_body: [u8; 24],
    caps: u8,
    caps_confirmed: bool,
    ignore_refusals: usize,
    any: bool,
    known: Vec<[u8; 8]>,
    timeout: Duration,
    end: Instant,
    queue: VecDeque<[u8; 8]>,
    in_flight: Vec<[u8; 8]>,
    awaiting_reply: VecDeque<[u8; 8]>,
    results: BTreeMap<[u8; 8], Option<Outcome>>,
    last: BTreeMap<[u8; 8], (u8, u32)>,
    refused_all: bool,
    base_slots: BTreeMap<(u8, u16), BaseEntry>,
    delta_cache: BTreeMap<(u8, u16), (Vec<u8>, usize)>,
}

impl Ota {
    /// `builds`: the slot A and slot B images of one version. `timeout`: how long to wait while nothing advances.
    pub fn new(builds: [Vec<u8>; 2], targets: Targets, timeout: Duration, now: Instant) -> Result<Ota, Error> {
        validate_builds(&builds)?;
        let mut body = [0u8; 24];
        let (board, version, ..) = header(&builds[0]);
        body[0..4].copy_from_slice(&board.to_be_bytes());
        body[4..8].copy_from_slice(&version.to_be_bytes());
        for (s, img) in builds.iter().enumerate() {
            let (_, _, size, crc) = header(img);
            body[8 + 8 * s..12 + 8 * s].copy_from_slice(&size.to_be_bytes());
            body[12 + 8 * s..16 + 8 * s].copy_from_slice(&crc.to_be_bytes());
        }
        let (any, known, queue) = match targets {
            Targets::Any { known } => (true, known, VecDeque::new()),
            Targets::Macs(macs) => {
                let mut q = VecDeque::new();
                for mut m in macs {
                    m.make_ascii_uppercase();
                    if !q.contains(&m) {
                        q.push_back(m);
                    }
                }
                if q.is_empty() {
                    return Err(Error::Ota("no sensor to update".into()));
                }
                (false, vec![], q)
            }
        };
        let results = queue.iter().map(|m| (*m, None)).collect();
        let reloc_bmaps = compute_reloc_bitmaps(&builds);
        Ok(Ota {
            builds,
            reloc_bmaps,
            offer_body: body,
            caps: CAPS_DEFAULT,
            caps_confirmed: false,
            ignore_refusals: 0,
            any,
            known,
            timeout,
            end: now + timeout,
            queue,
            in_flight: vec![],
            awaiting_reply: VecDeque::new(),
            results,
            last: BTreeMap::new(),
            refused_all: false,
            base_slots: BTreeMap::new(),
            delta_cache: BTreeMap::new(),
        })
    }

    /// Override advertised OTA capability bits (defaults to [`CAPS_DEFAULT`] = `CAP_RELOC | CAP_DELTA`).
    pub fn with_caps(mut self, caps: u8) -> Self {
        self.caps = caps;
        self
    }

    /// Register a known historical `[slot_a, slot_b]` build pair of the same board in the base-image catalog so
    /// sensors running that build receive intra-page `COPY_ACTIVE` + `LITERAL` bindiff patches (`CAP_DELTA`).
    pub fn add_base_build(&mut self, base_builds: [Vec<u8>; 2]) -> Result<(), Error> {
        validate_builds(&base_builds)?;
        let [slot_a, slot_b] = base_builds;
        self.add_base_slot(0, slot_a)?;
        self.add_base_slot(1, slot_b)?;
        Ok(())
    }

    /// Register a single validated historical slot image (`active_slot` in `0..=1`) in the base-image catalog.
    /// If two distinct base images for the same `(active_slot, crc14)` collide, that key degrades safely to pure
    /// sparse relocation (`MODE_RELOC_SPARSE`) without guessing.
    pub fn add_base_slot(&mut self, active_slot: usize, img: Vec<u8>) -> Result<(), Error> {
        let (board_id, _, _, crc) = validate_slot_image(active_slot, &img)?;
        let target_board = self.build().0;
        if board_id != target_board {
            return Err(Error::Ota(format!(
                "base slot image board ID {board_id:#010x} does not match target board ID {target_board:#010x}"
            )));
        }
        let crc14 = (crc & DELTA_CRC_MASK) as u16;
        let key = (active_slot as u8, crc14);
        match self.base_slots.get(&key) {
            None => {
                self.base_slots.insert(key, BaseEntry::Unique(img));
            }
            Some(BaseEntry::Unique(existing)) if existing[OFFSET..] != img[OFFSET..] => {
                self.base_slots.insert(key, BaseEntry::Ambiguous);
            }
            _ => {}
        }
        self.delta_cache.clear();
        Ok(())
    }

    /// The board ID and version offered.
    pub fn build(&self) -> (u32, u32) {
        let (b, v, ..) = header(&self.builds[0]);
        (b, v)
    }

    fn offer(&mut self, mac: [u8; 8], step: &mut Step) {
        let mut p = mac.to_vec();
        p.extend_from_slice(&self.offer_body);
        if self.caps != 0 {
            p.push(self.caps);
        }
        step.send.push(host::ows(OWS_SUB_OTA_OFFER, &p));
        self.awaiting_reply.push_back(mac);
        if mac != ANY {
            self.in_flight.push(mac);
        }
    }

    /// The first offers (all of them for `Any`; up to 8 MACs, the rest as these finish).
    pub fn start(&mut self) -> Vec<Vec<u8>> {
        let mut step = Step::default();
        if self.any {
            self.offer(ANY, &mut step);
        } else {
            while self.in_flight.len() < IN_FLIGHT {
                let Some(m) = self.queue.pop_front() else { break };
                self.offer(m, &mut step);
            }
        }
        step.send
    }

    /// One packet from the gateway (others than ours are ignored: ACK and answer them as usual).
    pub fn handle(&mut self, p: &Packet, now: Instant) -> Step {
        let mut step = Step::default();
        if let Some(r) = p.ows(OWS_SUB_OTA_OFFER) {
            if self.ignore_refusals > 0 && r == [HOST_REFUSED] {
                self.ignore_refusals -= 1;
                return step;
            }
            let Some(mac) = self.awaiting_reply.pop_front() else { return step };
            if r == [0] {
                self.caps_confirmed = true;
                step.events.push(Event::Staged(mac));
            } else if r == [HOST_REFUSED] && !self.caps_confirmed && self.caps != 0 {
                // Legacy gateway rejected the 33-byte capability-extended offer: retry transparently as 32-byte V1.
                self.caps = 0;
                let mut retry = vec![mac];
                self.ignore_refusals = self.awaiting_reply.len();
                retry.extend(self.awaiting_reply.drain(..));
                for m in &retry {
                    self.in_flight.retain(|x| x != m);
                }
                for m in retry {
                    self.offer(m, &mut step);
                }
            } else {
                step.events.push(Event::Refused(mac));
                if mac == ANY {
                    self.refused_all = true;
                } else {
                    self.in_flight.retain(|m| *m != mac);
                    self.results.insert(mac, Some(Outcome::Refused));
                    self.next(&mut step);
                }
            }
        } else if let Some(r) = p.ows(OWS_SUB_OTA_NEED).filter(|r| r.len() == 14) {
            let mac: [u8; 8] = r[..8].try_into().unwrap();
            if !self.any && !self.in_flight.contains(&mac) {
                return step;
            }
            let (slot, off, n) = (r[8], u32::from_be_bytes(r[9..13].try_into().unwrap()), r[13] as usize);
            let Some(img) = self.builds.get(slot as usize) else { return step };
            let img_len = img.len();
            let done = if (off & DELTA_TAG_MASK) == DELTA_BASE {
                if (self.caps & CAP_DELTA) == 0 || slot > 1 {
                    return step;
                }
                let crc14 = ((off >> 16) & DELTA_CRC_MASK) as u16;
                let stream_off = (off & 0xFFFF) as usize;
                let req_n = n.min(DELTA_MAX_LEN - stream_off);
                if req_n == 0 {
                    return step;
                }
                let key = (slot, crc14);
                if !self.delta_cache.contains_key(&key) {
                    let active_slot = 1 - slot;
                    let active_base = match self.base_slots.get(&(active_slot, crc14)) {
                        Some(BaseEntry::Unique(b)) => Some(b.as_slice()),
                        _ => None,
                    };
                    let encoded = encode_delta_stream(&self.builds, &self.reloc_bmaps, slot as usize, active_base);
                    self.delta_cache.insert(key, encoded);
                }
                let (stream, progress_cap) = &self.delta_cache[&key];
                let end_s = stream_off + req_n;
                let mut cur = stream_off;
                while cur < end_s {
                    let chunk_end = (cur + CHUNK).min(end_s);
                    let wire_off = (off & 0xFFFF_0000) | (cur as u32);
                    let mut d = Vec::with_capacity(4 + (chunk_end - cur));
                    d.extend_from_slice(&wire_off.to_be_bytes());
                    for idx in cur..chunk_end {
                        d.push(stream.get(idx).copied().unwrap_or(DELTA_MODE_END));
                    }
                    step.send.push(host::ows(OWS_SUB_OTA_DATA, &d));
                    cur = chunk_end;
                }
                let p0 = PAGE_SIZE.min(img_len);
                if stream.is_empty() || *progress_cap <= p0 {
                    p0
                } else {
                    p0 + (end_s.min(stream.len()) * (*progress_cap - p0)) / stream.len()
                }
            } else if off >= RELOC_BASE {
                if (self.caps & CAP_RELOC) == 0 {
                    return step;
                }
                let rel = (off - RELOC_BASE) as usize;
                let page = rel / RELOC_BMAP_LEN;
                let k = rel % RELOC_BMAP_LEN;
                let Some(bmap) = self.reloc_bmaps.get(page).filter(|_| page >= 1 && k < RELOC_BMAP_LEN) else {
                    return step;
                };
                let end_k = (k + n).min(RELOC_BMAP_LEN);
                let mut cur_k = k;
                while cur_k < end_k {
                    let wire_off = RELOC_BASE + (page * RELOC_BMAP_LEN + cur_k) as u32;
                    let mut d = wire_off.to_be_bytes().to_vec();
                    d.extend_from_slice(&bmap[cur_k..(cur_k + CHUNK).min(end_k)]);
                    step.send.push(host::ows(OWS_SUB_OTA_DATA, &d));
                    cur_k += CHUNK;
                }
                // Credit only completed pages prior to `page` while probing the 128 B bitmap:
                // if relocation hits, the next request advances to `page + 1`; if it misses and
                // falls back to literal streaming at `page * PAGE_SIZE`, `done` never moves backwards.
                (page * PAGE_SIZE).min(img_len)
            } else {
                let (off_u, end) = (off as usize, (off as usize + n).min(img_len));
                let mut k = off_u;
                while k < end {
                    let mut d = (k as u32).to_be_bytes().to_vec();
                    d.extend_from_slice(&img[k..(k + CHUNK).min(end)]);
                    step.send.push(host::ows(OWS_SUB_OTA_DATA, &d));
                    k += CHUNK;
                }
                off_u + n
            };
            if self.last.get(&mac) != Some(&(slot, off)) {
                self.last.insert(mac, (slot, off));
                self.end = self.end.max(now + Duration::from_secs(60));
            }
            step.events.push(Event::Progress { mac, slot, done, total: img_len });
        } else if let Some(r) = p.ows(OWS_SUB_OTA_DONE).filter(|r| r.len() >= 13) {
            let mac: [u8; 8] = r[..8].try_into().unwrap();
            let st = r[8];
            if !self.any && !self.in_flight.contains(&mac) && !self.results.contains_key(&mac) {
                return step;
            }
            if !self.any || st == 0 || self.results.get(&mac) != Some(&Some(Outcome::Done(0))) {
                self.results.insert(mac, Some(Outcome::Done(st)));
            }
            step.events.push(Event::Done { mac, status: st });
            self.in_flight.retain(|m| *m != mac);
            self.next(&mut step);
            if !self.in_flight.is_empty() || (self.any && !self.all_known_ok()) {
                self.end = self.end.max(now + self.timeout.min(Duration::from_secs(120)));
            }
        }
        step
    }

    fn next(&mut self, step: &mut Step) {
        if let Some(m) = self.queue.pop_front() {
            self.offer(m, step);
        }
    }

    fn all_known_ok(&self) -> bool {
        !self.known.is_empty() && self.known.iter().all(|k| self.results.get(k) == Some(&Some(Outcome::Done(0))))
    }

    /// Whether it is over: every target reported (or was refused), every known sensor ok (`Any`), the gateway refused
    /// the `Any` offer, or nothing advanced for the timeout.
    pub fn finished(&self, now: Instant) -> bool {
        self.refused_all
            || now >= self.end
            || (!self.any && self.in_flight.is_empty() && self.queue.is_empty())
            || (self.any && self.all_known_ok())
    }

    /// Each sensor's outcome (TimedOut for those that did not report).
    pub fn results(&self) -> BTreeMap<[u8; 8], Outcome> {
        self.results.iter().map(|(m, o)| (*m, o.unwrap_or(Outcome::TimedOut))).collect()
    }

    /// Whether the gateway refused the `Any` offer.
    pub fn refused(&self) -> bool {
        self.refused_all
    }

    /// The packet that withdraws every staged offer: send it at the end, whatever happened.
    pub fn cancel() -> Vec<u8> {
        let mut p = ANY.to_vec();
        p.extend_from_slice(&[0; 24]);
        host::ows(OWS_SUB_OTA_OFFER, &p)
    }
}

/// An update over a blocking link: GW_FLAG_OTA on for it (and back as it was after), the offers, the blocks, the
/// results; the offers are withdrawn at the end. `events` sees what happens (Staged: press the buttons now).
pub fn run<L: ByteLink>(
    link: &mut Link<L>,
    builds: [Vec<u8>; 2],
    targets: Targets,
    timeout: Duration,
    events: &mut dyn FnMut(&Event),
) -> Result<BTreeMap<[u8; 8], Outcome>, Error> {
    let mut ota = Ota::new(builds, targets, timeout, Instant::now())?;
    let (on, _) = link.flags(None)?.ok_or_else(|| Error::Ota("no answer to the flags: not our gateway?".into()))?;
    link.flags(Some(on | host::FLAG_OTA))?;
    let r = (|| -> Result<_, Error> {
        for p in ota.start() {
            link.send_raw(&p)?;
        }
        while !ota.finished(Instant::now()) {
            let Some(p) = link.read(Duration::from_millis(500))? else { continue };
            let step = ota.handle(&p, Instant::now());
            for s in &step.send {
                link.send_raw(s)?;
            }
            for e in &step.events {
                events(e);
            }
        }
        Ok(())
    })();
    let _ = link.send_raw(&Ota::cancel());
    let _ = link.flags(Some(on));
    r?;
    if ota.refused() {
        return Err(Error::Ota("the gateway refused the offer".into()));
    }
    Ok(ota.results())
}
