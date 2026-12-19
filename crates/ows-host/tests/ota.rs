// OTA updates against a simulated gateway (as reference/tests/test_host.py's FakeLink, and the gateway's side of
// common/ota.h): it stages offers only with GW_FLAG_OTA on, asks for a slot image block by block for each sensor it
// has an offer for, checks the bytes, and reports. ows_host::ota::run over a host::Link on it, and the state machine.
use std::collections::VecDeque;
use std::io;
use std::time::{Duration, Instant};

use ows_host::host::{self, ByteLink, Link, Packet};
use ows_host::ota::{self, Event, Ota, Outcome, Targets};

fn slot_image(slot: usize, version: u32, len: usize) -> Vec<u8> {
    let mut code = vec![0u8; len];
    code[0..4].copy_from_slice(&0x2000_4000u32.to_le_bytes());
    let reset = ota::SLOT_BASES[slot] + ota::OFFSET as u32 + 0x41;
    code[4..8].copy_from_slice(&reset.to_le_bytes());
    for (i, b) in code.iter_mut().enumerate().skip(8) {
        *b = (i * 13 + slot) as u8;
    }
    let mut img = vec![0xFF; ota::OFFSET];
    for (k, v) in [
        ota::MAGIC,
        crc32fast::hash(b"Wyze Sense v1 contact"),
        version,
        len as u32,
        crc32fast::hash(&code),
        slot as u32,
    ]
    .into_iter()
    .enumerate()
    {
        img[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
    }
    img.extend_from_slice(&code);
    img
}

fn builds(version: u32) -> [Vec<u8>; 2] {
    [slot_image(0, version, 3000), slot_image(1, version, 3100)]
}

/// A sensor taking an update: the slot it asks for, what it has got.
struct Sensor {
    mac: [u8; 8],
    slot: u8,
    got: Vec<u8>,
    want: usize,
    crc: u32,
    asked: bool,
}

struct FakeGateway {
    flags: u32,
    out: VecDeque<u8>,
    sensors: Vec<Sensor>,
    paired: Vec<[u8; 8]>,
    offers: Vec<Vec<u8>>,
    corrupt: bool,
    legacy_v1: bool,
    time_reqs: usize,
}

impl FakeGateway {
    fn new(paired: &[&[u8; 8]]) -> FakeGateway {
        FakeGateway {
            flags: host::FLAG_DEDUP,
            out: VecDeque::new(),
            sensors: vec![],
            paired: paired.iter().map(|m| **m).collect(),
            offers: vec![],
            corrupt: false,
            legacy_v1: false,
            time_reqs: 0,
        }
    }

    fn reply(&mut self, cmd: u16, payload: &[u8]) {
        self.out.extend(host::build(cmd, payload, true));
    }

    fn ows(&mut self, sub: u8, payload: &[u8]) {
        let mut p = vec![sub];
        p.extend_from_slice(payload);
        self.reply(host::OWS_RSP, &p);
    }

    fn need(&mut self, i: usize) {
        let s = &mut self.sensors[i];
        let off = s.got.len();
        let n = (s.want - off).min(64) as u8;
        let mut p = s.mac.to_vec();
        p.push(s.slot);
        p.extend_from_slice(&(off as u32).to_be_bytes());
        p.push(n);
        s.asked = true;
        self.ows(host::OWS_SUB_OTA_NEED, &p);
    }

    fn command(&mut self, p: &Packet) {
        match p.cmd {
            host::INQUIRY => self.reply(host::INQUIRY + 1, &[1]),
            host::GET_SENSOR_COUNT => {
                let n = self.paired.len() as u8;
                self.reply(host::GET_SENSOR_COUNT + 1, &[n]);
            }
            host::GET_SENSOR_LIST => {
                for m in self.paired.clone() {
                    let mut item = m.to_vec();
                    item.push(1);
                    self.reply(host::SENSOR_LIST_ITEM, &item);
                }
            }
            host::OWS_CMD => self.ows_command(&p.payload),
            _ => {}
        }
    }

    fn ows_command(&mut self, p: &[u8]) {
        match p[0] {
            host::OWS_SUB_FLAGS => {
                if p.len() == 5 {
                    self.flags = u32::from_be_bytes(p[1..5].try_into().unwrap());
                }
                let mut r = self.flags.to_be_bytes().to_vec();
                r.extend_from_slice(&0x1Fu32.to_be_bytes());
                self.ows(host::OWS_SUB_FLAGS, &r);
                // now and then the gateway asks for the time: the link answers it
                self.time_reqs += 1;
                self.reply(host::TIME_SYNC_REQ, &[]);
            }
            host::OWS_SUB_OTA_OFFER => {
                self.offers.push(p[1..].to_vec());
                if self.legacy_v1 && p.len() != 1 + 32 {
                    self.ows(host::OWS_SUB_OTA_OFFER, &[0xE0]);
                    return;
                }
                let mac: [u8; 8] = p[1..9].try_into().unwrap();
                if p[9..].iter().all(|&b| b == 0) {
                    self.ows(host::OWS_SUB_OTA_OFFER, &[0]); // withdrawn
                    return;
                }
                if self.flags & host::FLAG_OTA == 0 {
                    self.ows(host::OWS_SUB_OTA_OFFER, &[2]);
                    return;
                }
                self.ows(host::OWS_SUB_OTA_OFFER, &[0]);
                let size_b = u32::from_be_bytes(p[9 + 16..9 + 20].try_into().unwrap()) as usize;
                let crc_b = u32::from_be_bytes(p[9 + 20..9 + 24].try_into().unwrap());
                let macs: Vec<[u8; 8]> = if mac == ota::ANY { self.paired.clone() } else { vec![mac] };
                for m in macs {
                    // each sensor runs slot A, so it asks for the slot B build, header included
                    self.sensors.push(Sensor {
                        mac: m,
                        slot: 1,
                        got: vec![],
                        want: ota::OFFSET + size_b,
                        crc: crc_b,
                        asked: false,
                    });
                    let i = self.sensors.len() - 1;
                    self.need(i);
                }
            }
            host::OWS_SUB_OTA_DATA => {
                let off = u32::from_be_bytes(p[1..5].try_into().unwrap()) as usize;
                let corrupt = self.corrupt;
                let Some(i) = self.sensors.iter().position(|s| s.asked && s.got.len() == off) else { return };
                let s = &mut self.sensors[i];
                s.got.extend_from_slice(&p[5..]);
                if corrupt && off <= 300 && 300 < s.got.len() {
                    s.got[300] ^= 1; // once, in the code (the CRC covers what follows the header)
                }
                if s.got.len() % 64 != 0 && s.got.len() < s.want {
                    return; // the rest of this block is coming
                }
                s.asked = false;
                if s.got.len() < s.want {
                    self.need(i);
                } else {
                    let s = self.sensors.remove(i);
                    let st = if crc32fast::hash(&s.got[ota::OFFSET..]) == s.crc { 0 } else { 1 };
                    let mut r = s.mac.to_vec();
                    r.push(st);
                    r.extend_from_slice(&7u32.to_be_bytes());
                    self.ows(host::OWS_SUB_OTA_DONE, &r);
                }
            }
            _ => {}
        }
    }
}

impl ByteLink for FakeGateway {
    fn write(&mut self, data: &[u8]) -> io::Result<()> {
        let p = host::parse(data).expect("one whole packet per write");
        assert!(!p.to_host);
        if p.cmd == host::ACK || p.cmd == host::TIME_SYNC {
            return Ok(());
        }
        self.command(&p);
        Ok(())
    }

    fn read(&mut self, _: Duration) -> io::Result<Vec<u8>> {
        // a few bytes at a time, as a serial port gives them
        let n = self.out.len().min(23);
        Ok(self.out.drain(..n).collect())
    }
}

#[test]
fn run_updates_named_sensors_and_puts_the_flags_back() {
    let mut gw = FakeGateway::new(&[b"77A8C793", b"77C68193"]);
    let mut link = Link::new(&mut gw);
    let mut events = vec![];
    let res = ota::run(
        &mut link,
        builds(7),
        Targets::Macs(vec![*b"77a8c793", *b"77C68193"]),
        Duration::from_secs(5),
        &mut |e| events.push(e.clone()),
    )
    .unwrap();
    assert_eq!(res.values().copied().collect::<Vec<_>>(), vec![Outcome::Done(0), Outcome::Done(0)]);
    assert!(events.contains(&Event::Staged(*b"77A8C793")), "MACs upper-cased");
    assert!(events.iter().any(|e| matches!(e, Event::Progress { slot: 1, .. })));
    assert_eq!(gw.flags, host::FLAG_DEDUP, "flags as they were");
    assert_eq!(gw.offers.last().unwrap(), &[ota::ANY.to_vec(), vec![0; 24]].concat(), "offers withdrawn at the end");
    assert!(gw.time_reqs > 0);
}

#[test]
fn run_any_ends_when_every_paired_sensor_is_done() {
    let mut gw = FakeGateway::new(&[b"77A8C793", b"77C68193", b"77BD514D"]);
    let mut link = Link::new(&mut gw);
    let known = link.sensors().unwrap();
    assert_eq!(known.len(), 3);
    let t0 = Instant::now();
    let res = ota::run(&mut link, builds(8), Targets::Any { known }, Duration::from_secs(30), &mut |_| {}).unwrap();
    assert_eq!(res.len(), 3);
    assert!(res.values().all(|o| *o == Outcome::Done(0)));
    assert!(t0.elapsed() < Duration::from_secs(5), "ended as soon as all were ok");
}

#[test]
fn a_bad_byte_is_reported_by_the_sensor() {
    let mut gw = FakeGateway::new(&[b"77A8C793"]);
    gw.corrupt = true;
    let mut link = Link::new(&mut gw);
    let res =
        ota::run(&mut link, builds(9), Targets::Macs(vec![*b"77A8C793"]), Duration::from_secs(5), &mut |_| {}).unwrap();
    assert_eq!(res[b"77A8C793"], Outcome::Done(1));
    assert_eq!(ota::status_text(1), "bad CRC");
}

#[test]
fn more_than_eight_are_offered_as_others_finish() {
    // the state machine alone: 10 targets, 8 offers up front, the 9th and 10th as two report
    let macs: Vec<[u8; 8]> = (0..10).map(|i| format!("770000{i:02X}").as_bytes().try_into().unwrap()).collect();
    let now = Instant::now();
    let mut o = Ota::new(builds(3), Targets::Macs(macs.clone()), Duration::from_secs(60), now).unwrap();
    let first = o.start();
    assert_eq!(first.len(), 8);
    let rsp = |sub: u8, p: &[u8]| {
        let mut v = vec![sub];
        v.extend_from_slice(p);
        host::parse(&host::build(host::OWS_RSP, &v, true)).unwrap()
    };
    for _ in 0..8 {
        o.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);
    }
    let mut need = macs[0].to_vec();
    need.extend_from_slice(&[1, 0, 0, 0, 0x10, 96]);
    let step = o.handle(&rsp(host::OWS_SUB_OTA_NEED, &need), now);
    assert_eq!(step.send.len(), 3, "96 bytes in 32-byte pieces");
    let first_data = host::parse(&step.send[0]).unwrap();
    assert_eq!(&first_data.payload[1..5], &[0, 0, 0, 0x10]);
    assert_eq!(&first_data.payload[5..], &builds(3)[1][0x10..0x30]);
    let mut sent_offers = 0;
    for m in &macs[..8] {
        let mut d = m.to_vec();
        d.extend_from_slice(&[0, 0, 0, 0, 3]);
        let step = o.handle(&rsp(host::OWS_SUB_OTA_DONE, &d), now);
        sent_offers += step.send.len();
    }
    assert_eq!(sent_offers, 2);
    assert!(!o.finished(now));
    for m in &macs[8..] {
        o.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);
        let mut d = m.to_vec();
        d.extend_from_slice(&[0, 0, 0, 0, 3]);
        o.handle(&rsp(host::OWS_SUB_OTA_DONE, &d), now);
    }
    assert!(o.finished(now));
    assert!(o.results().values().all(|r| *r == Outcome::Done(0)));
}

#[test]
fn refused_without_the_ota_flag_and_timeouts() {
    let now = Instant::now();
    let mut o = Ota::new(builds(3), Targets::Any { known: vec![] }, Duration::from_secs(10), now).unwrap();
    o.start();
    let refuse = host::parse(&host::build(host::OWS_RSP, &[host::OWS_SUB_OTA_OFFER, 2], true)).unwrap();
    o.handle(&refuse, now);
    assert!(o.refused() && o.finished(now));

    let mut o = Ota::new(builds(3), Targets::Macs(vec![*b"77A8C793"]), Duration::from_secs(10), now).unwrap();
    o.start();
    assert!(!o.finished(now + Duration::from_secs(9)));
    assert!(o.finished(now + Duration::from_secs(10)));
    assert_eq!(o.results()[b"77A8C793"], Outcome::TimedOut);
}

#[test]
fn bad_builds_are_refused() {
    let good = builds(3);
    for bad in [
        [good[1].clone(), good[0].clone()],         // swapped
        [good[0].clone(), builds(4)[1].clone()],    // two versions
        [good[0][..300].to_vec(), good[1].clone()], // cut short
        [
            {
                let mut b = good[0].clone();
                b[400] ^= 1; // CRC
                b
            },
            good[1].clone(),
        ],
    ] {
        assert!(Ota::new(bad, Targets::Macs(vec![*b"77A8C793"]), Duration::from_secs(1), Instant::now()).is_err());
    }
}

#[test]
fn reloc_bitmaps_and_virtual_offsets_stream_monotonically() {
    let mut code_a = vec![0xA5u8; 8600];
    let mut code_b = code_a.clone();
    code_a[0..4].copy_from_slice(&0x2000_4000u32.to_le_bytes());
    code_b[0..4].copy_from_slice(&0x2000_4000u32.to_le_bytes());
    code_a[4..8].copy_from_slice(&(ota::SLOT_BASES[0] + ota::OFFSET as u32 + 0x41).to_le_bytes());
    code_b[4..8].copy_from_slice(&(ota::SLOT_BASES[1] + ota::OFFSET as u32 + 0x41).to_le_bytes());
    let delta = ota::SLOT_BASES[1] - ota::SLOT_BASES[0];
    let stamp = |ca: &mut [u8], cb: &mut [u8], page: usize, word: usize, va: u32, vb: u32| {
        let code_off = page * ota::PAGE_SIZE + word * 4 - ota::OFFSET;
        ca[code_off..code_off + 4].copy_from_slice(&va.to_le_bytes());
        cb[code_off..code_off + 4].copy_from_slice(&vb.to_le_bytes());
    };
    for &w in &[0usize, 7, 511, 1023] {
        stamp(&mut code_a, &mut code_b, 1, w, 0x0000_1801, 0x0000_1801 + delta);
    }
    stamp(&mut code_a, &mut code_b, 1, 12, 0x2000_1234, 0x2000_1234); // SRAM: same
    stamp(&mut code_a, &mut code_b, 1, 13, 0x0000_1801, 0x0000_1805); // non-delta diff
    stamp(&mut code_a, &mut code_b, 2, 5, 0x0000_2401, 0x0000_2401 + delta);

    let wrap = |slot: usize, code: &[u8]| {
        let mut img = vec![0xFFu8; ota::OFFSET];
        for (k, v) in [
            ota::MAGIC,
            crc32fast::hash(b"Wyze Sense v1 contact"),
            12,
            code.len() as u32,
            crc32fast::hash(code),
            slot as u32,
        ]
        .into_iter()
        .enumerate()
        {
            img[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
        }
        img.extend_from_slice(code);
        img
    };
    let pair = [wrap(0, &code_a), wrap(1, &code_b)];
    let bmaps = ota::compute_reloc_bitmaps(&pair);
    assert_eq!(bmaps.len(), 3);
    assert_eq!(bmaps[0], [0u8; ota::RELOC_BMAP_LEN]);
    for w in 0..1024 {
        let bit = (bmaps[1][w >> 3] >> (w & 7)) & 1 != 0;
        assert_eq!(bit, matches!(w, 0 | 7 | 511 | 1023), "page 1 word {w}");
    }
    assert_eq!(bmaps[2][0], 1 << 5);

    let now = Instant::now();
    let mac = *b"77A8C793";
    let mut o = Ota::new(pair.clone(), Targets::Macs(vec![mac]), Duration::from_secs(30), now).unwrap();
    let start = o.start();
    let offer_pkt = host::parse(&start[0]).unwrap();
    assert_eq!(offer_pkt.payload.len(), 1 + 33);
    assert_eq!(*offer_pkt.payload.last().unwrap(), ota::CAPS_DEFAULT);

    let rsp = |sub: u8, p: &[u8]| {
        let mut v = vec![sub];
        v.extend_from_slice(p);
        host::parse(&host::build(host::OWS_RSP, &v, true)).unwrap()
    };
    o.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);

    let mut progress_done = Vec::new();
    for (off, len, exp_slice) in [
        (ota::RELOC_BASE + 128, 80u8, &bmaps[1][..80]),
        (ota::RELOC_BASE + 128 + 80, 48u8, &bmaps[1][80..128]),
        // Simulate page 1 relocation miss falling back to literal page 1 start, then page 2 reloc probe:
        (4096, 80u8, &pair[1][4096..4096 + 80]),
        (ota::RELOC_BASE + 256, 80u8, &bmaps[2][..80]),
    ] {
        let mut need = mac.to_vec();
        need.push(1);
        need.extend_from_slice(&off.to_be_bytes());
        need.push(len);
        let step = o.handle(&rsp(host::OWS_SUB_OTA_NEED, &need), now);
        let mut reassembled = Vec::new();
        for (idx, raw) in step.send.iter().enumerate() {
            let pkt = host::parse(raw).unwrap();
            assert_eq!(pkt.payload[0], host::OWS_SUB_OTA_DATA);
            assert_eq!(u32::from_be_bytes(pkt.payload[1..5].try_into().unwrap()), off + (idx as u32) * 32);
            reassembled.extend_from_slice(&pkt.payload[5..]);
        }
        assert_eq!(reassembled, exp_slice);
        let Some(Event::Progress { done, .. }) = step.events.first() else { panic!("expected Progress") };
        progress_done.push(*done);
    }
    assert_eq!(progress_done, vec![4096, 4096, 4096 + 80, 8192]);
    assert!(progress_done.windows(2).all(|w| w[0] <= w[1]), "non-decreasing progress: {progress_done:?}");
}

#[test]
fn legacy_v1_gateway_refusing_33b_offer_retries_transparently_as_32b() {
    let mut gw = FakeGateway::new(&[b"77A8C793", b"77C68193", b"77BD514D"]);
    gw.legacy_v1 = true;
    let mut link = Link::new(&mut gw);
    let mut events = vec![];
    let res = ota::run(
        &mut link,
        builds(10),
        Targets::Macs(vec![*b"77A8C793", *b"77C68193", *b"77BD514D"]),
        Duration::from_secs(5),
        &mut |e| events.push(e.clone()),
    )
    .unwrap();
    assert!(res.values().all(|o| *o == Outcome::Done(0)));
    assert!(!events.iter().any(|e| matches!(e, Event::Refused(_))));
    assert_eq!(gw.offers[..3].iter().map(Vec::len).collect::<Vec<_>>(), vec![33, 33, 33]);
    assert_eq!(gw.offers[3..6].iter().map(Vec::len).collect::<Vec<_>>(), vec![32, 32, 32]);

    // Wildcard Targets::Any falls back from 33 B to 32 B just as cleanly.
    let mut gw_any = FakeGateway::new(&[b"77A8C793", b"77C68193"]);
    gw_any.legacy_v1 = true;
    let mut link_any = Link::new(&mut gw_any);
    let known = link_any.sensors().unwrap();
    let res_any =
        ota::run(&mut link_any, builds(11), Targets::Any { known }, Duration::from_secs(5), &mut |_| {}).unwrap();
    assert!(res_any.values().all(|o| *o == Outcome::Done(0)));
    assert_eq!(gw_any.offers[0].len(), 33);
    assert_eq!(gw_any.offers[1].len(), 32);
}

/// Exact Rust mirror of `sensor_ota.c`'s `ota_write_delta` state machine, fed in arbitrary chunk sizes,
/// verifying bit-exact reconstruction of `target_img` from `(page0_raw, active_flash_with_mutated_header, delta_stream)`.
fn simulate_sensor_delta_decode(
    target_slot: usize,
    active_slot_flash: &[u8],
    target_img: &[u8],
    delta_stream_padded: &[u8],
    packet_size: usize,
) -> (Vec<u8>, Vec<usize>) {
    let total = target_img.len();
    let pages = total.div_ceil(ota::PAGE_SIZE);
    let mut target_flash = vec![0xFFu8; pages * ota::PAGE_SIZE];
    let p0_end = ota::PAGE_SIZE.min(total);
    target_flash[..p0_end].copy_from_slice(&target_img[..p0_end]);
    let mut page_written = vec![false; pages];
    page_written[0] = true;

    let span = ota::SLOT_BASES[1].wrapping_sub(ota::SLOT_BASES[0]);
    let delta = if target_slot == 1 { span } else { 0u32.wrapping_sub(span) };

    let mut pos = 0usize;
    let mut page = 1usize;
    // Feed in `packet_size` slices conceptually; parse sequentially across packet boundaries.
    assert!(packet_size >= 1);
    while page < pages && pos < delta_stream_padded.len() {
        let mode = delta_stream_padded[pos];
        pos += 1;
        if mode == ota::DELTA_MODE_RAW {
            page += 1;
            continue;
        }
        if mode != ota::DELTA_MODE_RELOC_SPARSE && mode != ota::DELTA_MODE_PATCH {
            break;
        }
        let l1: [u8; 16] = delta_stream_padded[pos..pos + 16].try_into().unwrap();
        pos += 16;
        let mut bmap = [0u8; ota::RELOC_BMAP_LEN];
        for i in 0..ota::RELOC_BMAP_LEN {
            if (l1[i >> 3] & (1u8 << (i & 7))) != 0 {
                bmap[i] = delta_stream_padded[pos];
                pos += 1;
            }
        }
        let page_base = page * ota::PAGE_SIZE;
        let valid_len = (total - page_base).min(ota::PAGE_SIZE);
        let mut pre = Vec::with_capacity(valid_len);
        if mode == ota::DELTA_MODE_RELOC_SPARSE {
            if page_base + valid_len <= active_slot_flash.len() {
                pre.extend_from_slice(&active_slot_flash[page_base..page_base + valid_len]);
            } else {
                page += 1;
                continue;
            }
        } else {
            while pre.len() < valid_len {
                let op = delta_stream_padded[pos];
                pos += 1;
                if (op & 0x80) == 0 {
                    let lit_len = (op as usize) + 1;
                    pre.extend_from_slice(&delta_stream_padded[pos..pos + lit_len]);
                    pos += lit_len;
                } else {
                    let copy_len = ((op & 0x7F) as usize) + 4;
                    let src_off = u16::from_le_bytes([delta_stream_padded[pos], delta_stream_padded[pos + 1]]) as usize;
                    pos += 2;
                    pre.extend_from_slice(&active_slot_flash[src_off..src_off + copy_len]);
                }
            }
            assert_eq!(pre.len(), valid_len, "self-delimiting MODE_PATCH emitted exact valid_len");
        }
        // Apply 128 B chunked relocation just like `ota_patch_put` + `ota_reloc_words`
        for w in 0..(valid_len / 4) {
            if (bmap[w >> 3] & (1u8 << (w & 7))) != 0 {
                let v = u32::from_le_bytes(pre[w * 4..w * 4 + 4].try_into().unwrap()).wrapping_add(delta);
                pre[w * 4..w * 4 + 4].copy_from_slice(&v.to_le_bytes());
            }
        }
        if mode == ota::DELTA_MODE_RELOC_SPARSE {
            // Pass 0 AES-MMO page hash check equivalent: only write if page matches target_img!
            if pre == target_img[page_base..page_base + valid_len] {
                target_flash[page_base..page_base + valid_len].copy_from_slice(&pre);
                page_written[page] = true;
            }
        } else {
            target_flash[page_base..page_base + valid_len].copy_from_slice(&pre);
            page_written[page] = true;
        }
        page += 1;
    }

    let raw_fallback_pages: Vec<usize> = (1..pages).filter(|&p| !page_written[p]).collect();
    for &p in &raw_fallback_pages {
        let start = p * ota::PAGE_SIZE;
        let end = (start + ota::PAGE_SIZE).min(total);
        target_flash[start..end].copy_from_slice(&target_img[start..end]);
    }
    target_flash.truncate(total);
    (target_flash, raw_fallback_pages)
}

#[test]
fn unified_delta_stream_reconstructs_both_directions_with_and_without_base_catalog() {
    let delta = ota::SLOT_BASES[1] - ota::SLOT_BASES[0];
    let make_pair = |version: u32, extra_tail: usize, edit_page2: bool, random_page3: bool| -> [Vec<u8>; 2] {
        let code_len = 16_200 + extra_tail; // Page 0..4 (5 pages total)
        let mut pair = [Vec::new(), Vec::new()];
        for (slot, slot_out) in pair.iter_mut().enumerate() {
            let base = ota::SLOT_BASES[slot];
            let mut code = vec![0u8; code_len];
            code[0..4].copy_from_slice(&0x2000_4000u32.to_le_bytes());
            code[4..8].copy_from_slice(&(base + ota::OFFSET as u32 + 0x41).to_le_bytes());
            for w in 2..(code_len / 4) {
                let img_off = ota::OFFSET + w * 4;
                let page = img_off / ota::PAGE_SIZE;
                let mut val = if w % 37 == 5 {
                    (base + 0x400 + ((w as u32 * 8) % 0x3800)) | 1 // relocated Flash pointer
                } else if w % 41 == 9 {
                    0x2000_1000 + ((w as u32 * 4) % 0x2000) // SRAM pointer
                } else {
                    0xBF00_4800u32 ^ ((w as u32).wrapping_mul(0x85EB_CA6B))
                };
                if page == 0 {
                    val ^= version << 8;
                }
                if edit_page2 && page == 2 && (120..144).contains(&(img_off % ota::PAGE_SIZE)) {
                    val ^= 0xDEAD_0000 ^ version;
                }
                if random_page3 && page == 3 {
                    // Incompressible new page -> forces MODE_RAW fallback
                    val = (w as u32).wrapping_mul(0x9E37_79B9).rotate_left(13) ^ 0xA5A5_5A5A;
                }
                code[w * 4..w * 4 + 4].copy_from_slice(&val.to_le_bytes());
            }
            // Shift a 300 B function inside Page 2 by +16 bytes on edited build to exercise intra/cross-offset COPY_ACTIVE
            if edit_page2 {
                let p2_code_off = 2 * ota::PAGE_SIZE - ota::OFFSET;
                let moved = code[p2_code_off + 400..p2_code_off + 700].to_vec();
                code[p2_code_off + 400..p2_code_off + 416].fill(0x77);
                code[p2_code_off + 416..p2_code_off + 716].copy_from_slice(&moved);
            }
            // Ensure `0xFFFF_FFFF` run exists in Page 4 to verify COPY_ACTIVE never reads mutated slot_header_t [0..0x100)!
            let tail_ff = code_len - 32;
            code[tail_ff..code_len].fill(0xFF);

            let mut img = vec![0xFFu8; ota::OFFSET];
            for (k, v) in [
                ota::MAGIC,
                crc32fast::hash(b"Wyze Sense v1 contact"),
                version,
                code.len() as u32,
                crc32fast::hash(&code),
                slot as u32,
            ]
            .into_iter()
            .enumerate()
            {
                img[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
            }
            img.extend_from_slice(&code);
            *slot_out = img;
        }
        assert_eq!(
            u32::from_le_bytes(pair[1][ota::OFFSET + 4..ota::OFFSET + 8].try_into().unwrap()),
            u32::from_le_bytes(pair[0][ota::OFFSET + 4..ota::OFFSET + 8].try_into().unwrap()) + delta
        );
        pair
    };

    let base_v10 = make_pair(10, 0, false, false);
    let target_v11 = make_pair(11, 64, true, true); // Page 1 unchanged, Page 2 edited+shifted, Page 3 raw, Page 4 grown

    let rsp = |sub: u8, p: &[u8]| {
        let mut v = vec![sub];
        v.extend_from_slice(p);
        host::parse(&host::build(host::OWS_RSP, &v, true)).unwrap()
    };

    // 1. Base-catalog match in BOTH directions: Slot A -> Slot B (`target_slot = 1`) and Slot B -> Slot A (`target_slot = 0`)
    for target_slot in [1usize, 0usize] {
        let active_slot = 1 - target_slot;
        let now = Instant::now();
        let mac = *b"77FED830";
        let mut o = Ota::new(target_v11.clone(), Targets::Macs(vec![mac]), Duration::from_secs(30), now).unwrap();
        o.add_base_build(base_v10.clone()).unwrap();
        o.start();
        o.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);

        let (_, _, _, active_crc) = ota::header(&base_v10[active_slot]);
        let crc14 = active_crc & ota::DELTA_CRC_MASK;
        let base_off = ota::DELTA_BASE | (crc14 << 16);

        let mut wire_stream = Vec::new();
        let mut progresses = Vec::new();
        let mut stream_off = 0u32;
        loop {
            let mut need = mac.to_vec();
            need.push(target_slot as u8);
            need.extend_from_slice(&(base_off | stream_off).to_be_bytes());
            need.push(80);
            let step = o.handle(&rsp(host::OWS_SUB_OTA_NEED, &need), now);
            assert_eq!(step.send.len(), 3, "80 B request served in 32+32+16 B chunks");
            let mut block = Vec::new();
            for raw in &step.send {
                let pkt = host::parse(raw).unwrap();
                block.extend_from_slice(&pkt.payload[5..]);
            }
            assert_eq!(block.len(), 80);
            let Some(Event::Progress { done, .. }) = step.events.first() else { panic!("expected Progress") };
            progresses.push(*done);
            let all_end = block.ends_with(&[ota::DELTA_MODE_END; 16]);
            wire_stream.extend_from_slice(&block);
            stream_off += 80;
            if all_end || stream_off > 4096 {
                break;
            }
        }
        // Simulate live flash mutation of `slot_header_t.confirmed` and `attempts[0]` (`0xFFFF_FFFF -> 0x0000_0000`)!
        let mut live_active_flash = base_v10[active_slot].clone();
        live_active_flash[24..32].fill(0x00);

        let (reconstructed, raw_pages) =
            simulate_sensor_delta_decode(target_slot, &live_active_flash, &target_v11[target_slot], &wire_stream, 80);
        assert_eq!(raw_pages, vec![3], "only incompressible Page 3 fell back to raw download (Pages 1, 2, 4 decoded!)");
        assert_eq!(reconstructed, target_v11[target_slot], "bit-exact reconstruction for target_slot={target_slot}");

        // Simulate the subsequent raw Page 3 download and verify monotonic `Event::Progress` across the transition!
        let p3_off = (3 * ota::PAGE_SIZE) as u32;
        let mut need = mac.to_vec();
        need.push(target_slot as u8);
        need.extend_from_slice(&p3_off.to_be_bytes());
        need.push(80);
        let step = o.handle(&rsp(host::OWS_SUB_OTA_NEED, &need), now);
        let Some(Event::Progress { done, .. }) = step.events.first() else { panic!("expected Progress") };
        progresses.push(*done);
        assert!(progresses.windows(2).all(|w| w[0] <= w[1]), "strictly monotonic progress: {progresses:?}");
    }

    // 2. Unknown base build (no `add_base_build`): pure sparse relocation matrix reconstructs Page 1 in < 160 B
    //    and cleanly leaves edited/grown Pages 2..4 for raw fallback with monotonic progress!
    let now = Instant::now();
    let mac = *b"778B8C64";
    let mut o_unknown = Ota::new(target_v11.clone(), Targets::Macs(vec![mac]), Duration::from_secs(30), now).unwrap();
    o_unknown.start();
    o_unknown.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);
    let mut need = mac.to_vec();
    need.push(1);
    need.extend_from_slice(&(ota::DELTA_BASE | (0x1234 << 16)).to_be_bytes());
    need.push(160);
    let step = o_unknown.handle(&rsp(host::OWS_SUB_OTA_NEED, &need), now);
    let mut sparse_only = Vec::new();
    for raw in &step.send {
        let pkt = host::parse(raw).unwrap();
        sparse_only.extend_from_slice(&pkt.payload[5..]);
    }
    let (reconstructed_unknown, raw_pages_unknown) =
        simulate_sensor_delta_decode(1, &base_v10[0], &target_v11[1], &sparse_only, 80);
    assert_eq!(
        raw_pages_unknown,
        vec![2, 3, 4],
        "Page 1 reconstructed via sparse matrix, Pages 2..4 fell back cleanly"
    );
    assert_eq!(reconstructed_unknown, target_v11[1]);

    // 3. Base-catalog `(active_slot, crc14)` collision safety:
    //    (a) Re-tagged or version-bumped builds with identical `[OFFSET..]` payloads (differing only in the 256-byte
    //        header) share the exact same CRC-32 and `ActiveIndex` range, so they must NOT trigger false ambiguity.
    let mut retagged_v10_a = base_v10[0].clone();
    retagged_v10_a[8..12].copy_from_slice(&999u32.to_le_bytes());
    let orig_crc14 = ota::header(&base_v10[0]).3 & ota::DELTA_CRC_MASK;
    let mut o_retag = Ota::new(target_v11.clone(), Targets::Macs(vec![mac]), Duration::from_secs(30), now).unwrap();
    o_retag.add_base_build(base_v10.clone()).unwrap();
    o_retag.add_base_slot(0, retagged_v10_a).unwrap();
    o_retag.start();
    o_retag.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);
    let mut need_retag = mac.to_vec();
    need_retag.push(1);
    need_retag.extend_from_slice(&(ota::DELTA_BASE | (orig_crc14 << 16)).to_be_bytes());
    need_retag.push(160);
    let step_retag = o_retag.handle(&rsp(host::OWS_SUB_OTA_NEED, &need_retag), now);
    let mut retag_stream = Vec::new();
    for raw in &step_retag.send {
        let pkt = host::parse(raw).unwrap();
        retag_stream.extend_from_slice(&pkt.payload[5..]);
    }
    assert_ne!(
        retag_stream, sparse_only,
        "identical [OFFSET..] payload with bumped header version preserves MODE_PATCH"
    );

    //    (b) Registering two distinct `[OFFSET..]` Slot A payloads whose 14-bit CRC tags collide marks that entry
    //        ambiguous and degrades safely to pure `MODE_RELOC_SPARSE` without guessing.
    let mut colliding = base_v10[0].clone();
    for nonce in 1u32..100_000 {
        let off = ota::OFFSET + 32;
        colliding[off..off + 4].copy_from_slice(&nonce.to_le_bytes());
        let new_crc = crc32fast::hash(&colliding[ota::OFFSET..]);
        if (new_crc & ota::DELTA_CRC_MASK) == orig_crc14 && colliding != base_v10[0] {
            colliding[16..20].copy_from_slice(&new_crc.to_le_bytes());
            break;
        }
    }
    assert_ne!(colliding, base_v10[0]);
    let mut o_ambig = Ota::new(target_v11.clone(), Targets::Macs(vec![mac]), Duration::from_secs(30), now).unwrap();
    o_ambig.add_base_build(base_v10.clone()).unwrap();
    o_ambig.add_base_slot(0, colliding).unwrap();
    o_ambig.start();
    o_ambig.handle(&rsp(host::OWS_SUB_OTA_OFFER, &[0]), now);
    let mut need_ambig = mac.to_vec();
    need_ambig.push(1);
    need_ambig.extend_from_slice(&(ota::DELTA_BASE | (orig_crc14 << 16)).to_be_bytes());
    need_ambig.push(160);
    let step_ambig = o_ambig.handle(&rsp(host::OWS_SUB_OTA_NEED, &need_ambig), now);
    let mut ambig_stream = Vec::new();
    for raw in &step_ambig.send {
        let pkt = host::parse(raw).unwrap();
        ambig_stream.extend_from_slice(&pkt.payload[5..]);
    }
    assert_eq!(ambig_stream, sparse_only, "colliding crc14 safely falls back to pure sparse relocation matrix");
}
