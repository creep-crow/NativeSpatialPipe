use abi_stable::std_types::RVec;
use bridge_api::RMetadataFrame;
use eac3::OamdPayload;
#[cfg(feature = "bridge-perf")]
use std::time::Instant;
use truehd::structs::oamd::ObjectAudioMetadataPayload;

use crate::logging::{RepeatCounter, bridge_log};
use crate::shared::SharedState;

pub(crate) use bridge_common::objects::declare_object_channels;

/// Build [`RMetadataFrame`]s from an OAMD payload parsed from E-AC3, one per
/// sub-frame update block (`block_updates` `0..N`) across every object element.
///
/// Fixed channels are described by the frame's channel labels. For mixed
/// presentations (`bed_only == false`), we emit dynamic-object events, sparse
/// object↔channel declarations (on the first block only, with objects sitting
/// after the `num_bed_channels` fixed channels in PCM order), and bed gain
/// automation for any exposed fixed channel (LFE at channel 0 when present).
/// For bed-only presentations (`bed_only == true`), `object_channels` and
/// dynamic `events` remain empty while every exposed bed channel receives its
/// OAMD `channel_gains` mapped to its PCM channel index.
///
/// Names are not emitted: the engine derives fixed-channel names from labels
/// and falls back to `Obj_<id>` for unnamed objects, which matches the
/// legacy generated names exactly.
pub(crate) fn build_eac3_metadata_frames(
    oamd: &OamdPayload,
    evo_base: u64,
    frame_sample_pos: u64,
    num_bed_channels: usize,
    object_channel_count: usize,
    bed_only: bool,
    shared: &mut SharedState,
) -> Vec<RMetadataFrame> {
    let bed_pcm_channels =
        eac3_bed_pcm_channel_map(oamd, num_bed_channels, object_channel_count, bed_only);

    let dynamic_objects = if bed_only {
        0
    } else {
        oamd.object_count
            .saturating_sub(oamd.bed_or_isf_objects)
            .min(object_channel_count)
    };
    let mut declared_this_payload = false;
    let mut take_object_channels = |shared: &mut SharedState| -> RVec<bridge_api::RObjectChannel> {
        if bed_only || declared_this_payload {
            return RVec::new();
        }
        declared_this_payload = true;
        let current: RVec<bridge_api::RObjectChannel> = (0..dynamic_objects)
            .map(|k| bridge_api::RObjectChannel {
                id: (10 + k) as u32,
                channel: (num_bed_channels + k) as u32,
            })
            .collect();
        declare_object_channels(&mut shared.declared_object_channels, current)
    };

    let mut frames = Vec::new();
    for element in &oamd.elements {
        let eac3::OamdElementKind::Object(ref obj_element) = element.kind else {
            continue;
        };
        for (block_idx, block_update) in obj_element.block_updates.iter().enumerate() {
            let sample_offset = u64::try_from(block_update.offset).unwrap_or(0);
            let sample_pos = evo_base + sample_offset;
            let ramp_duration = u32::try_from(block_update.ramp_duration).unwrap_or(0);
            let (events, channel_gains) = extract_eac3_block(
                oamd,
                obj_element,
                block_idx,
                sample_pos,
                sample_offset,
                ramp_duration,
                object_channel_count,
                bed_only,
                &bed_pcm_channels,
            );
            let object_channels = take_object_channels(shared);
            frames.push(RMetadataFrame {
                events,
                object_channels,
                channel_gains,
                name_updates: RVec::new(),
                sample_pos,
                ramp_duration,
            });
        }
    }

    if frames.is_empty() {
        let object_channels = take_object_channels(shared);
        frames.push(RMetadataFrame {
            events: RVec::new(),
            object_channels,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: frame_sample_pos,
            ramp_duration: 0,
        });
    }

    frames
}

/// Map each flattened E-AC-3 `oamd.bed_assignment` index to its PCM channel
/// index in `build_eac3_object_output_pcm_and_labels`:
/// - `BedChannel::LowFrequencyEffects` -> `Some(0)` when `num_bed_channels > 0`
///   (i.e. `core.lfe_channel.is_some()`).
/// - `BedChannel::LowFrequencyEffects2` -> `None` (excluded from `CorePcmFrame`
///   and `eac3_pure_bed_object_labels`).
/// - Non-LFE bed channels -> `Some((num_bed_channels + non_lfe_idx) as u32)`
///   only in bed-only presentations (`bed_only == true`) when
///   `non_lfe_idx < object_channel_count`; unexposed core bed channels in mixed
///   presentations map to `None`.
fn eac3_bed_pcm_channel_map(
    oamd: &OamdPayload,
    num_bed_channels: usize,
    object_channel_count: usize,
    bed_only: bool,
) -> Vec<Option<u32>> {
    let mut map = Vec::new();
    let mut non_lfe_idx = 0usize;
    let mut lfe_mapped = false;
    for &ch in oamd.bed_assignment.iter().flatten() {
        match ch {
            eac3::BedChannel::LowFrequencyEffects => {
                if num_bed_channels > 0 && !lfe_mapped {
                    lfe_mapped = true;
                    map.push(Some(0));
                } else {
                    map.push(None);
                }
            }
            eac3::BedChannel::LowFrequencyEffects2 => {
                map.push(None);
            }
            _ => {
                if bed_only && non_lfe_idx < object_channel_count {
                    map.push(Some((num_bed_channels + non_lfe_idx) as u32));
                } else {
                    map.push(None);
                }
                non_lfe_idx += 1;
            }
        }
    }
    map
}

/// An E-AC3 object gain (dB, −∞ for a muted object) as an event's `gain_db`:
/// −∞ becomes the `i8::MIN` the host mutes on, an object the stream gave no
/// gain plays at 0 dB.
fn event_gain_db(gain_db: Option<f32>) -> i8 {
    match gain_db {
        Some(db) if db.is_finite() => db.round().clamp(-127.0, 127.0) as i8,
        Some(db) if db == f32::NEG_INFINITY => i8::MIN,
        _ => 0,
    }
}

/// Extract dynamic-object events and bed `channel_gains` for one sub-frame
/// update block of an E-AC-3 OAMD object element.
#[allow(clippy::too_many_arguments)]
fn extract_eac3_block(
    oamd: &OamdPayload,
    obj_element: &eac3::OamdObjectElement,
    block_idx: usize,
    sample_pos: u64,
    sample_offset: u64,
    ramp_duration: u32,
    object_channel_count: usize,
    bed_only: bool,
    bed_pcm_channels: &[Option<u32>],
) -> (RVec<bridge_api::REvent>, RVec<bridge_api::RChannelGain>) {
    let dynamic_objects = if bed_only {
        0
    } else {
        oamd.object_count
            .saturating_sub(oamd.bed_or_isf_objects)
            .min(object_channel_count)
    };
    let mut events: RVec<bridge_api::REvent> = RVec::with_capacity(dynamic_objects);
    let mut channel_gains: RVec<bridge_api::RChannelGain> = RVec::new();

    for (obj_idx, blocks) in obj_element.object_blocks.iter().enumerate() {
        let Some(block) = blocks.get(block_idx) else {
            continue;
        };

        if obj_idx < oamd.bed_or_isf_objects {
            if let Some(Some(channel)) = bed_pcm_channels.get(obj_idx) {
                channel_gains.push(bridge_api::RChannelGain {
                    channel: *channel,
                    gain_db: event_gain_db(block.gain_db),
                });
            }
            continue;
        }
        if bed_only {
            continue;
        }

        let dynamic_idx = obj_idx - oamd.bed_or_isf_objects;
        if dynamic_idx >= object_channel_count {
            continue;
        }
        let id = (10 + dynamic_idx) as u32;
        let has_pos = block.valid_position;
        let pos: [f64; 3] = if has_pos {
            match block.position.as_ref() {
                Some(p) => [
                    ((p.x as f64).clamp(0.0, 1.0) - 0.5) * 2.0,
                    (0.5 - (p.y as f64).clamp(0.0, 1.0)) * 2.0,
                    (p.z as f64).clamp(-1.0, 1.0),
                ],
                None => [0.0; 3],
            }
        } else {
            [0.0; 3]
        };
        let size: [f64; 3] = block
            .size
            .map(|s| [s[0] as f64, s[1] as f64, s[2] as f64])
            .unwrap_or([0.0, 0.0, 0.0]);

        if size != [0.0, 0.0, 0.0] {
            bridge_log!(
                log::Level::Info,
                "[harletty][object-size] non-zero detected obj_idx={} dyn_idx={} id={} sample_pos={} sample_offset={} has_pos={} size={:?} ramp={}",
                obj_idx,
                dynamic_idx,
                id,
                sample_pos,
                sample_offset,
                has_pos,
                size,
                ramp_duration
            );
        }
        if block.distance.is_some()
            || block.screen_factor.is_some()
            || block.depth_factor.is_some()
            || block.anchor != eac3::ObjectAnchor::Room
        {
            bridge_log!(
                log::Level::Info,
                "[harletty][oamd] visual attrs obj_idx={} dyn_idx={} id={} sample_pos={} sample_offset={} anchor={:?} distance={:?} screen_factor={:?} depth_factor={:?} size={:?}",
                obj_idx,
                dynamic_idx,
                id,
                sample_pos,
                sample_offset,
                block.anchor,
                block.distance,
                block.screen_factor,
                block.depth_factor,
                size
            );
        }

        events.push(bridge_api::REvent {
            id,
            sample_pos,
            has_pos,
            pos,
            gain_db: event_gain_db(block.gain_db),
            size,
            ramp_duration,
        });
    }

    (events, channel_gains)
}

/// Convert an E-AC3 OAMD payload into the dynamic-object event list across all
/// sub-frame blocks (`id = 10 + dynamic_idx`, matching the object↔channel
/// declaration).
#[cfg(test)]
fn extract_eac3_events(
    oamd: &OamdPayload,
    base_sample_pos: u64,
    object_channel_count: usize,
) -> RVec<bridge_api::REvent> {
    let mut events = RVec::new();
    for element in &oamd.elements {
        let eac3::OamdElementKind::Object(ref obj_element) = element.kind else {
            continue;
        };
        for (block_idx, block_update) in obj_element.block_updates.iter().enumerate() {
            let sample_offset = u64::try_from(block_update.offset).unwrap_or(0);
            let sample_pos = base_sample_pos + sample_offset;
            let ramp_duration = u32::try_from(block_update.ramp_duration).unwrap_or(0);
            let (block_events, _) = extract_eac3_block(
                oamd,
                obj_element,
                block_idx,
                sample_pos,
                sample_offset,
                ramp_duration,
                object_channel_count,
                false,
                &[],
            );
            events.extend(block_events);
        }
    }
    events
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::dolby::test_bridge::TestBridge;

    fn empty_oamd_payload() -> OamdPayload {
        OamdPayload {
            version: 0,
            object_count: 1,
            alternate_object_present: false,
            element_count: 0,
            beds: 1,
            bed_instances: 1,
            bed_or_isf_objects: 1,
            dynamic_objects: 0,
            isf_in_use: false,
            isf_index: None,
            bed_assignment: vec![vec![eac3::BedChannel::LowFrequencyEffects]],
            elements: Vec::new(),
        }
    }

    #[test]
    fn eac3_metadata_declares_objects_sparsely() {
        let mut bridge = TestBridge::new(false);
        let mut payload = empty_oamd_payload();
        payload.object_count = 3;
        payload.dynamic_objects = 2;

        // Two dynamic objects after one fixed (LFE) channel: ids 10/11 on
        // channels 1/2, declared on the first frame only.
        let frames = build_eac3_metadata_frames(&payload, 0, 0, 1, 2, false, &mut bridge.shared);
        assert_eq!(frames.len(), 1);
        let meta = &frames[0];
        let decl: Vec<(u32, u32)> = meta
            .object_channels
            .iter()
            .map(|oc| (oc.id, oc.channel))
            .collect();
        assert_eq!(decl, vec![(10, 1), (11, 2)]);
        assert!(meta.name_updates.is_empty());

        // Unchanged declaration → sparse (empty) re-emission.
        let again = build_eac3_metadata_frames(&payload, 0, 0, 1, 2, false, &mut bridge.shared);
        assert_eq!(again.len(), 1);
        assert!(again[0].object_channels.is_empty());
    }

    /// An object's OAMD gain reaches its event in dB, and a muted object as
    /// the host's −∞ sentinel rather than at full level.
    #[test]
    fn eac3_extract_events_carries_the_object_gain_in_db() {
        use eac3::{OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock};

        let gains = [
            Some(0.0),
            Some(-6.0),
            Some(15.0),
            Some(-49.0),
            Some(f32::NEG_INFINITY),
            None,
        ];
        let mut payload = empty_oamd_payload();
        payload.object_count = gains.len();
        payload.beds = 0;
        payload.bed_instances = 0;
        payload.bed_or_isf_objects = 0;
        payload.dynamic_objects = gains.len();
        payload.element_count = 1;
        payload.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(eac3::OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![OamdBlockUpdate {
                    offset: 0,
                    ramp_duration: 0,
                }],
                object_blocks: gains
                    .iter()
                    .map(|&gain_db| {
                        vec![OamdObjectBlock {
                            gain_db,
                            ..OamdObjectBlock::default()
                        }]
                    })
                    .collect(),
            }),
        }];

        let events = extract_eac3_events(&payload, 0, gains.len());
        let event_gains: Vec<i8> = events.iter().map(|e| e.gain_db).collect();
        assert_eq!(event_gains, [0, -6, 15, -49, i8::MIN, 0]);
    }

    /// Anisotropic OAMD size [w, d, h] is preserved end-to-end without any
    /// L2-norm or single-axis collapse.
    #[test]
    fn eac3_extract_events_preserves_anisotropic_size() {
        use eac3::{
            OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock, OamdObjectElement,
            ObjectAnchor, Vec3,
        };

        let block = OamdObjectBlock {
            inactive: false,
            basic_info_status: 0,
            basic_info_blocks: None,
            render_info_status: 0,
            render_info_blocks: None,
            anchor: ObjectAnchor::Room,
            gain_db: Some(0.0),
            gain_from_previous_object: false,
            priority: None,
            valid_position: true,
            differential_position: false,
            position: Some(Vec3 {
                x: 0.5,
                y: 0.5,
                z: 0.5,
            }),
            distance: None,
            // Anisotropic: width=0.2, depth=0.5, height=0.9 — must survive.
            size: Some([0.2, 0.5, 0.9]),
            screen_factor: None,
            depth_factor: None,
            additional_data_bytes: 0,
        };
        let payload = OamdPayload {
            version: 0,
            object_count: 1,
            alternate_object_present: false,
            element_count: 1,
            beds: 0,
            bed_instances: 0,
            bed_or_isf_objects: 0,
            dynamic_objects: 1,
            isf_in_use: false,
            isf_index: None,
            bed_assignment: Vec::new(),
            elements: vec![OamdElement {
                element_index: 1,
                byte_length: 0,
                kind: OamdElementKind::Object(OamdObjectElement {
                    sample_offset: 0,
                    block_updates: vec![OamdBlockUpdate {
                        offset: 0,
                        ramp_duration: 0,
                    }],
                    object_blocks: vec![vec![block]],
                }),
            }],
        };

        let events = extract_eac3_events(&payload, 0, 1);
        let dynamic = events.iter().find(|e| e.has_pos).expect("dynamic event");
        let expected: [f64; 3] = [0.2_f32 as f64, 0.5_f32 as f64, 0.9_f32 as f64];
        for axis in 0..3 {
            assert!(
                (dynamic.size[axis] - expected[axis]).abs() < 1e-6,
                "axis {axis}: got {} expected {}",
                dynamic.size[axis],
                expected[axis]
            );
        }
    }

    #[test]
    fn eac3_multi_block_oamd_emits_frame_per_block_with_timing_gains_and_sparse_decl() {
        use eac3::{
            BedChannel, OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock,
            OamdObjectElement, Vec3,
        };

        let mut bridge = TestBridge::new(false);
        let mut payload = empty_oamd_payload();
        payload.object_count = 2;
        payload.bed_or_isf_objects = 1;
        payload.dynamic_objects = 1;
        payload.bed_assignment = vec![vec![BedChannel::LowFrequencyEffects]];
        payload.element_count = 1;
        payload.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![
                    OamdBlockUpdate {
                        offset: 0,
                        ramp_duration: 64,
                    },
                    OamdBlockUpdate {
                        offset: 256,
                        ramp_duration: 128,
                    },
                ],
                object_blocks: vec![
                    // Bed object 0 (LFE): -3 dB then -9 dB
                    vec![
                        OamdObjectBlock {
                            gain_db: Some(-3.0),
                            ..OamdObjectBlock::default()
                        },
                        OamdObjectBlock {
                            gain_db: Some(-9.0),
                            ..OamdObjectBlock::default()
                        },
                    ],
                    // Dynamic object 0 (id 10): block 0 vs block 1
                    vec![
                        OamdObjectBlock {
                            gain_db: Some(0.0),
                            valid_position: true,
                            position: Some(Vec3 {
                                x: 0.0,
                                y: 0.5,
                                z: 0.0,
                            }),
                            ..OamdObjectBlock::default()
                        },
                        OamdObjectBlock {
                            gain_db: Some(-6.0),
                            valid_position: true,
                            position: Some(Vec3 {
                                x: 1.0,
                                y: 0.5,
                                z: 0.5,
                            }),
                            ..OamdObjectBlock::default()
                        },
                    ],
                ],
            }),
        }];

        let frames =
            build_eac3_metadata_frames(&payload, 1000, 1000, 1, 1, false, &mut bridge.shared);
        assert_eq!(frames.len(), 2);

        // Block 0: sparse object_channels declaration emitted here only.
        assert_eq!(frames[0].sample_pos, 1000);
        assert_eq!(frames[0].ramp_duration, 64);
        assert_eq!(frames[0].object_channels.len(), 1);
        assert_eq!(frames[0].object_channels[0].id, 10);
        assert_eq!(frames[0].object_channels[0].channel, 1);
        assert_eq!(frames[0].channel_gains.len(), 1);
        assert_eq!(frames[0].channel_gains[0].channel, 0);
        assert_eq!(frames[0].channel_gains[0].gain_db, -3);
        assert_eq!(frames[0].events.len(), 1);
        assert_eq!(frames[0].events[0].id, 10);
        assert_eq!(frames[0].events[0].sample_pos, 1000);
        assert_eq!(frames[0].events[0].ramp_duration, 64);
        assert_eq!(frames[0].events[0].gain_db, 0);

        // Block 1: distinct timing, gain, and empty object_channels.
        assert_eq!(frames[1].sample_pos, 1256);
        assert_eq!(frames[1].ramp_duration, 128);
        assert!(frames[1].object_channels.is_empty());
        assert_eq!(frames[1].channel_gains.len(), 1);
        assert_eq!(frames[1].channel_gains[0].channel, 0);
        assert_eq!(frames[1].channel_gains[0].gain_db, -9);
        assert_eq!(frames[1].events.len(), 1);
        assert_eq!(frames[1].events[0].id, 10);
        assert_eq!(frames[1].events[0].sample_pos, 1256);
        assert_eq!(frames[1].events[0].ramp_duration, 128);
        assert_eq!(frames[1].events[0].gain_db, -6);
    }

    #[test]
    fn eac3_mixed_bed_mutes_map_to_i8_min_and_unexposed_core_beds_are_omitted() {
        use eac3::{
            BedChannel, OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock,
            OamdObjectElement,
        };

        let mut bridge = TestBridge::new(false);
        let bed = vec![
            BedChannel::FrontLeft,
            BedChannel::FrontRight,
            BedChannel::Center,
            BedChannel::LowFrequencyEffects,
            BedChannel::SurroundLeft,
            BedChannel::SurroundRight,
        ];
        let mut payload = empty_oamd_payload();
        payload.object_count = 8; // 6 bed + 2 dynamic
        payload.bed_or_isf_objects = 6;
        payload.dynamic_objects = 2;
        payload.bed_assignment = vec![bed];
        payload.element_count = 1;
        payload.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![OamdBlockUpdate {
                    offset: 16,
                    ramp_duration: 32,
                }],
                object_blocks: vec![
                    vec![OamdObjectBlock {
                        gain_db: Some(-1.0),
                        ..Default::default()
                    }], // L (unexposed)
                    vec![OamdObjectBlock {
                        gain_db: Some(-2.0),
                        ..Default::default()
                    }], // R (unexposed)
                    vec![OamdObjectBlock {
                        gain_db: Some(-3.0),
                        ..Default::default()
                    }], // C (unexposed)
                    vec![OamdObjectBlock {
                        gain_db: Some(f32::NEG_INFINITY),
                        ..Default::default()
                    }], // LFE -> ch 0, muted
                    vec![OamdObjectBlock {
                        gain_db: Some(-4.0),
                        ..Default::default()
                    }], // Ls (unexposed)
                    vec![OamdObjectBlock {
                        gain_db: Some(-5.0),
                        ..Default::default()
                    }], // Rs (unexposed)
                    vec![OamdObjectBlock {
                        gain_db: Some(0.0),
                        ..Default::default()
                    }], // dyn 0
                    vec![OamdObjectBlock {
                        gain_db: Some(-6.0),
                        ..Default::default()
                    }], // dyn 1
                ],
            }),
        }];

        // Mixed presentation: total PCM channels = 1 (LFE) + 2 (dynamic) = 3.
        let frames =
            build_eac3_metadata_frames(&payload, 500, 500, 1, 2, false, &mut bridge.shared);
        assert_eq!(frames.len(), 1);
        let meta = &frames[0];
        assert_eq!(meta.channel_gains.len(), 1);
        assert_eq!(meta.channel_gains[0].channel, 0);
        assert_eq!(meta.channel_gains[0].gain_db, i8::MIN);
        assert_eq!(meta.events.len(), 2);

        // When core has no LFE (num_bed_channels = 0), no bed gains are emitted.
        let no_lfe_frames =
            build_eac3_metadata_frames(&payload, 500, 500, 0, 2, false, &mut bridge.shared);
        assert_eq!(no_lfe_frames.len(), 1);
        assert!(no_lfe_frames[0].channel_gains.is_empty());
    }

    #[test]
    fn eac3_bed_only_presentation_emits_channel_gains_with_empty_objects_and_events() {
        use eac3::{
            BedChannel, OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock,
            OamdObjectElement,
        };

        let mut bridge = TestBridge::new(false);
        let bed = vec![
            BedChannel::FrontLeft,
            BedChannel::FrontRight,
            BedChannel::Center,
            BedChannel::LowFrequencyEffects,
            BedChannel::SurroundLeft,
            BedChannel::SurroundRight,
        ];
        let mut payload = empty_oamd_payload();
        payload.object_count = 6;
        payload.bed_or_isf_objects = 6;
        payload.dynamic_objects = 0;
        payload.bed_assignment = vec![bed];
        payload.element_count = 1;
        payload.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![OamdBlockUpdate {
                    offset: 32,
                    ramp_duration: 256,
                }],
                object_blocks: vec![
                    vec![OamdObjectBlock {
                        gain_db: Some(-1.0),
                        ..Default::default()
                    }], // L -> ch 1
                    vec![OamdObjectBlock {
                        gain_db: Some(-2.0),
                        ..Default::default()
                    }], // R -> ch 2
                    vec![OamdObjectBlock {
                        gain_db: Some(-3.0),
                        ..Default::default()
                    }], // C -> ch 3
                    vec![OamdObjectBlock {
                        gain_db: Some(f32::NEG_INFINITY),
                        ..Default::default()
                    }], // LFE -> ch 0
                    vec![OamdObjectBlock {
                        gain_db: Some(-4.0),
                        ..Default::default()
                    }], // Ls -> ch 4
                    vec![OamdObjectBlock {
                        gain_db: Some(-5.0),
                        ..Default::default()
                    }], // Rs -> ch 5
                ],
            }),
        }];

        // With LFE in core (num_bed_channels = 1) and 5 JOC-reconstructed bed channels.
        let frames = build_eac3_metadata_frames(&payload, 200, 200, 1, 5, true, &mut bridge.shared);
        assert_eq!(frames.len(), 1);
        let meta = &frames[0];
        assert_eq!(meta.sample_pos, 232);
        assert_eq!(meta.ramp_duration, 256);
        assert!(meta.object_channels.is_empty());
        assert!(meta.events.is_empty());

        let gains: Vec<(u32, i8)> = meta
            .channel_gains
            .iter()
            .map(|cg| (cg.channel, cg.gain_db))
            .collect();
        assert_eq!(
            gains,
            vec![(1, -1), (2, -2), (3, -3), (0, i8::MIN), (4, -4), (5, -5)]
        );
    }

    #[test]
    fn eac3_multi_block_differential_and_reused_blocks_emit_adm_pos_gain_and_offsets() {
        use eac3::{
            OamdBlockUpdate, OamdElement, OamdElementKind, OamdObjectBlock, OamdObjectElement, Vec3,
        };

        let mut bridge = TestBridge::new(false);

        // Frame 0 reproducer: block 0 at (1.0, 0.0, 1.0) -6 dB offset 0,
        // block 1 differential (-1/62, +1/62, 0) resolved to (61/62, 1/62, 1.0),
        // reused -6 dB, block_offset_factor = 24 -> offset 768.
        let mut frame0 = empty_oamd_payload();
        frame0.object_count = 1;
        frame0.beds = 0;
        frame0.bed_instances = 0;
        frame0.bed_or_isf_objects = 0;
        frame0.dynamic_objects = 1;
        frame0.bed_assignment.clear();
        frame0.element_count = 1;
        frame0.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![
                    OamdBlockUpdate {
                        offset: 0,
                        ramp_duration: 0,
                    },
                    OamdBlockUpdate {
                        offset: 24 * 32,
                        ramp_duration: 512,
                    },
                ],
                object_blocks: vec![vec![
                    OamdObjectBlock {
                        gain_db: Some(-6.0),
                        valid_position: true,
                        differential_position: false,
                        position: Some(Vec3 {
                            x: 1.0,
                            y: 0.0,
                            z: 1.0,
                        }),
                        ..OamdObjectBlock::default()
                    },
                    OamdObjectBlock {
                        gain_db: Some(-6.0),
                        valid_position: true,
                        differential_position: true,
                        position: Some(Vec3 {
                            x: 61.0 / 62.0,
                            y: 1.0 / 62.0,
                            z: 1.0,
                        }),
                        ..OamdObjectBlock::default()
                    },
                ]],
            }),
        }];

        let frames0 = build_eac3_metadata_frames(&frame0, 0, 0, 0, 1, false, &mut bridge.shared);
        assert_eq!(frames0.len(), 2);
        assert_eq!(frames0[0].sample_pos, 0);
        assert_eq!(frames0[0].events[0].gain_db, -6);
        assert_eq!(frames0[0].events[0].pos, [1.0, 1.0, 1.0]);

        assert_eq!(frames0[1].sample_pos, 768);
        assert_eq!(frames0[1].events[0].sample_pos, 768);
        assert_eq!(frames0[1].events[0].gain_db, -6);
        assert!(frames0[1].events[0].has_pos);
        let expected_xy = (61.0_f32 / 62.0_f32 - 0.5) as f64 * 2.0;
        assert!(
            (frames0[1].events[0].pos[0] - expected_xy).abs() < 1e-4,
            "pos.x={}",
            frames0[1].events[0].pos[0]
        );
        assert!(
            (frames0[1].events[0].pos[1] - expected_xy).abs() < 1e-4,
            "pos.y={}",
            frames0[1].events[0].pos[1]
        );
        assert!((frames0[1].events[0].pos[2] - 1.0).abs() < 1e-6);

        // Frame 1 reproducer: block 0 at (0.0, 1.0, -1.0) -12 dB offset 0,
        // block 1 reuses both basic and render info, block_offset_factor = 47 -> offset 1504.
        let mut frame1 = frame0.clone();
        frame1.elements = vec![OamdElement {
            element_index: 1,
            byte_length: 0,
            kind: OamdElementKind::Object(OamdObjectElement {
                sample_offset: 0,
                block_updates: vec![
                    OamdBlockUpdate {
                        offset: 0,
                        ramp_duration: 0,
                    },
                    OamdBlockUpdate {
                        offset: 47 * 32,
                        ramp_duration: 0,
                    },
                ],
                object_blocks: vec![vec![
                    OamdObjectBlock {
                        gain_db: Some(-12.0),
                        valid_position: true,
                        differential_position: false,
                        position: Some(Vec3 {
                            x: 0.0,
                            y: 1.0,
                            z: -1.0,
                        }),
                        ..OamdObjectBlock::default()
                    },
                    OamdObjectBlock {
                        gain_db: Some(-12.0),
                        valid_position: true,
                        differential_position: false,
                        position: Some(Vec3 {
                            x: 0.0,
                            y: 1.0,
                            z: -1.0,
                        }),
                        ..OamdObjectBlock::default()
                    },
                ]],
            }),
        }];

        let frames1 =
            build_eac3_metadata_frames(&frame1, 1536, 1536, 0, 1, false, &mut bridge.shared);
        assert_eq!(frames1.len(), 2);
        assert_eq!(frames1[1].sample_pos, 1536 + 1504);
        assert_eq!(frames1[1].events[0].sample_pos, 1536 + 1504);
        assert_eq!(frames1[1].events[0].gain_db, -12);
        assert!(frames1[1].events[0].has_pos);
        assert_eq!(frames1[1].events[0].pos, [-1.0, -1.0, -1.0]);
    }
}

/// The TrueHD object metadata the bridge could not use, since the last reset.
///
/// Object content the bridge does not support (ISF objects, say) shows the
/// same condition on every OAMD frame, so each is logged on its 1st, 2nd,
/// 4th, 8th... frame only.
#[derive(Debug, Default)]
pub(crate) struct OamdWarnings {
    /// Frames skipped for having zero `num_obj_info_blocks` or empty `block_update_info`.
    pub(crate) unsupported_obj_info_blocks: RepeatCounter,
    /// Frames skipped for a bed assignment count other than 1.
    pub(crate) unsupported_bed_assignments: RepeatCounter,
    /// Frames skipped for carrying ISF objects.
    pub(crate) unsupported_isf_objects: RepeatCounter,
    /// Frames with objects missing their object data.
    pub(crate) missing_object_data: RepeatCounter,
    /// Frames with objects whose object data holds no block.
    pub(crate) empty_object_blocks: RepeatCounter,
    /// Frames with bed objects past the bed assignment.
    pub(crate) bed_index_out_of_range: RepeatCounter,
    /// Frames with objects that have no DAMF position.
    pub(crate) missing_damf_positions: RepeatCounter,
}

/// Build [`RMetadataFrame`]s from a TrueHD OAMD payload, one per sub-frame
/// update block (`block_update_info` `0..N`).
///
/// Fixed channels are described by the frame's channel labels; the metadata
/// carries the dynamic-object events, the sparse object↔channel declaration
/// (on the first emitted block per payload only), and the OAMD bed-gain
/// automation. Names are not emitted: the engine derives fixed-channel names
/// from labels and falls back to `Obj_<id>`, matching the legacy generated
/// names.
pub(crate) fn build_metadata_frames_from_oamd(
    oamd: &ObjectAudioMetadataPayload,
    evo_base: u64,
    declared_object_channels: &mut Option<RVec<bridge_api::RObjectChannel>>,
    warnings: &mut OamdWarnings,
    #[cfg(feature = "bridge-perf")] perf: &mut crate::perf::PerfStats,
) -> Vec<RMetadataFrame> {
    #[cfg(feature = "bridge-perf")]
    let events_started = Instant::now();
    let extracted_blocks = extract_truehd_blocks(oamd, evo_base, warnings);
    #[cfg(feature = "bridge-perf")]
    perf.record_build_metadata_events(events_started.elapsed());

    let mut frames = Vec::with_capacity(extracted_blocks.len());
    let mut declared_this_payload = false;
    for block in extracted_blocks {
        let object_channels = if declared_this_payload {
            RVec::new()
        } else {
            declared_this_payload = true;
            let current: RVec<bridge_api::RObjectChannel> = block
                .objects
                .iter()
                .map(|&(id, channel)| bridge_api::RObjectChannel {
                    id,
                    channel: channel as u32,
                })
                .collect();
            declare_object_channels(declared_object_channels, current)
        };

        frames.push(RMetadataFrame {
            events: block.events,
            object_channels,
            channel_gains: block.channel_gains,
            name_updates: RVec::new(),
            sample_pos: block.sample_pos,
            ramp_duration: block.ramp_duration,
        });
    }

    frames
}

/// Spatial events extracted from a single TrueHD OAMD update block.
struct ExtractedTruehdBlock {
    /// Block presentation timestamp in samples
    /// (`evo_base + sample_offset + 32 * block_offset_factor_bits`).
    sample_pos: u64,
    /// Block ramp duration in samples.
    ramp_duration: u32,
    /// Dynamic-object events (ids match `objects`).
    events: RVec<bridge_api::REvent>,
    /// OAMD gain automation for the bed members, by PCM channel.
    channel_gains: RVec<bridge_api::RChannelGain>,
    /// Dynamic-object declaration: (id, PCM channel).
    objects: Vec<(u32, usize)>,
}

fn extract_truehd_blocks(
    oamd: &ObjectAudioMetadataPayload,
    base_sample_pos: u64,
    warnings: &mut OamdWarnings,
) -> Vec<ExtractedTruehdBlock> {
    let object_count = oamd.object_count;
    let Some(object_element) = &oamd.object_element else {
        return Vec::new();
    };

    let md_update_info = &object_element.md_update_info;
    if md_update_info.num_obj_info_blocks == 0 || md_update_info.block_update_info.is_empty() {
        if let Some(frames) = warnings.unsupported_obj_info_blocks.note() {
            bridge_log!(
                log::Level::Warn,
                "atmos-bridge: unsupported OAMD with num_obj_info_blocks={} and block_update_info.len()={}; skipping metadata frame ({frames} frame(s) so far)",
                md_update_info.num_obj_info_blocks,
                md_update_info.block_update_info.len()
            );
        }
        return Vec::new();
    }
    if oamd.program_assignment.bed_assignment.len() != 1 {
        if let Some(frames) = warnings.unsupported_bed_assignments.note() {
            bridge_log!(
                log::Level::Warn,
                "atmos-bridge: unsupported OAMD with bed_assignment_count={} (expected 1); skipping metadata frame ({frames} frame(s) so far)",
                oamd.program_assignment.bed_assignment.len()
            );
        }
        return Vec::new();
    }
    if oamd.program_assignment.num_isf_objects != 0 {
        if let Some(frames) = warnings.unsupported_isf_objects.note() {
            bridge_log!(
                log::Level::Warn,
                "atmos-bridge: unsupported OAMD with num_isf_objects={} (expected 0); skipping metadata frame ({frames} frame(s) so far)",
                oamd.program_assignment.num_isf_objects
            );
        }
        return Vec::new();
    }

    let sample_offset = md_update_info.sample_offset as u64;
    let pos_vec = oamd.get_damf_pos();
    let bed_index_vec = oamd
        .program_assignment
        .bed_assignment
        .first()
        .map(|b| b.to_index_vec())
        .unwrap_or_default();

    let block_count = md_update_info
        .num_obj_info_blocks
        .min(md_update_info.block_update_info.len());
    let mut blocks = Vec::with_capacity(block_count);
    let mut missing_object_data = 0usize;
    let mut empty_object_blocks = 0usize;
    let mut bed_index_oob = 0usize;
    let mut missing_damf_pos = 0usize;

    for (block_idx, block_update) in md_update_info
        .block_update_info
        .iter()
        .take(md_update_info.num_obj_info_blocks)
        .enumerate()
    {
        let block_offset = 32u64 * (block_update.block_offset_factor_bits as u64);
        let sample_pos = base_sample_pos + sample_offset + block_offset;
        let ramp_duration = block_update.ramp_duration as u32;

        let mut events: RVec<bridge_api::REvent> = RVec::with_capacity(object_count);
        let mut channel_gains: RVec<bridge_api::RChannelGain> = RVec::new();
        let mut objects: Vec<(u32, usize)> = Vec::new();

        for i in 0..object_count {
            let Some(object_blocks) = object_element.object_data.get(i) else {
                missing_object_data += 1;
                continue;
            };
            let Some(object_data) = object_blocks.get(block_idx) else {
                empty_object_blocks += 1;
                continue;
            };

            if object_data.b_object_in_bed_or_isf {
                // Bed member: its channel is fixed (described by the frame's
                // labels); OAMD only contributes live gain automation.
                if bed_index_vec.get(i).is_none() {
                    bed_index_oob += 1;
                    continue;
                }
                channel_gains.push(bridge_api::RChannelGain {
                    channel: i as u32,
                    gain_db: object_data.object_basic_info.object_gain,
                });
                continue;
            }

            let id = (i + 10 - bed_index_vec.len()) as u32;
            let render = &object_data.object_render_info;
            let (has_pos, pos, size) = match pos_vec
                .get(i)
                .and_then(|raw_blocks| raw_blocks.get(block_idx))
            {
                Some(raw) if raw.len() >= 3 => (true, [raw[0], raw[1], raw[2]], render.object_size),
                Some(_) => (false, [0.0; 3], [0.0; 3]),
                None => {
                    missing_damf_pos += 1;
                    (false, [0.0; 3], [0.0; 3])
                }
            };

            objects.push((id, i));
            events.push(bridge_api::REvent {
                id,
                sample_pos,
                has_pos,
                pos,
                gain_db: object_data.object_basic_info.object_gain,
                size,
                ramp_duration,
            });
        }

        blocks.push(ExtractedTruehdBlock {
            sample_pos,
            ramp_duration,
            events,
            channel_gains,
            objects,
        });
    }

    if missing_object_data > 0
        && let Some(frames) = warnings.missing_object_data.note()
    {
        bridge_log!(
            log::Level::Warn,
            "atmos-bridge: missing object_data for {} object(s) (object_count={}); skipped ({frames} frame(s) so far)",
            missing_object_data,
            object_count
        );
    }
    if empty_object_blocks > 0
        && let Some(frames) = warnings.empty_object_blocks.note()
    {
        bridge_log!(
            log::Level::Warn,
            "atmos-bridge: empty object_data blocks for {} object(s); skipped ({frames} frame(s) so far)",
            empty_object_blocks
        );
    }
    if bed_index_oob > 0
        && let Some(frames) = warnings.bed_index_out_of_range.note()
    {
        bridge_log!(
            log::Level::Warn,
            "atmos-bridge: bed index out-of-range for {} object(s) (bed_index_len={}); skipped ({frames} frame(s) so far)",
            bed_index_oob,
            bed_index_vec.len()
        );
    }
    if missing_damf_pos > 0
        && let Some(frames) = warnings.missing_damf_positions.note()
    {
        bridge_log!(
            log::Level::Warn,
            "atmos-bridge: missing DAMF position for {} object(s); positions omitted ({frames} frame(s) so far)",
            missing_damf_pos
        );
    }

    blocks
}

/// TrueHD object metadata the bridge cannot use is counted once per frame.
#[cfg(test)]
mod truehd_oamd_warnings {
    use super::{OamdWarnings, build_metadata_frames_from_oamd, extract_truehd_blocks};
    use truehd::structs::oamd::{
        BedAssignment, BlockUpdateInfo, MDUpdateInfo, ObjectAudioMetadataPayload, ObjectElement,
        ObjectInfoBlock, ProgramAssignment,
    };

    /// One LFE bed object, then a dynamic one: what the bridge reads.
    fn usable() -> ObjectAudioMetadataPayload {
        let bed = ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        };
        ObjectAudioMetadataPayload {
            object_count: 2,
            program_assignment: ProgramAssignment {
                bed_assignment: vec![BedAssignment::with_lfe_only()],
                ..Default::default()
            },
            object_element: Some(ObjectElement {
                md_update_info: MDUpdateInfo {
                    num_obj_info_blocks: 1,
                    block_update_info: vec![BlockUpdateInfo::default()],
                    ..Default::default()
                },
                object_data: vec![vec![bed], vec![ObjectInfoBlock::default()]],
                ..Default::default()
            }),
            ..Default::default()
        }
    }

    fn element(oamd: &mut ObjectAudioMetadataPayload) -> &mut ObjectElement {
        oamd.object_element.as_mut().unwrap()
    }

    fn total(warnings: &OamdWarnings) -> u64 {
        [
            warnings.unsupported_obj_info_blocks,
            warnings.unsupported_bed_assignments,
            warnings.unsupported_isf_objects,
            warnings.missing_object_data,
            warnings.empty_object_blocks,
            warnings.bed_index_out_of_range,
            warnings.missing_damf_positions,
        ]
        .iter()
        .map(|counter: &crate::logging::RepeatCounter| counter.count())
        .sum()
    }

    /// Feed the same frame repeatedly: its condition is counted once per
    /// frame, and nothing else is.
    fn assert_counted_per_frame(
        oamd: &ObjectAudioMetadataPayload,
        counter: fn(&OamdWarnings) -> u64,
    ) {
        let mut warnings = OamdWarnings::default();
        for frames in 1..=20 {
            extract_truehd_blocks(oamd, 0, &mut warnings);
            assert_eq!(counter(&warnings), frames);
            assert_eq!(total(&warnings), frames, "{warnings:?}");
        }
    }

    #[test]
    fn a_usable_frame_counts_nothing() {
        let mut warnings = OamdWarnings::default();
        for _ in 0..3 {
            let blocks = extract_truehd_blocks(&usable(), 0, &mut warnings);
            assert_eq!(blocks.len(), 1);
            assert_eq!(blocks[0].events.len(), 1);
            assert_eq!(blocks[0].channel_gains.len(), 1);
        }
        assert_eq!(total(&warnings), 0);
    }

    #[test]
    fn zero_obj_info_blocks_are_counted_per_frame() {
        let mut oamd = usable();
        element(&mut oamd).md_update_info.num_obj_info_blocks = 0;
        assert_counted_per_frame(&oamd, |w| w.unsupported_obj_info_blocks.count());
        let mut declared = None;
        let mut warnings = OamdWarnings::default();
        #[cfg(feature = "bridge-perf")]
        let mut perf = crate::perf::PerfStats::default();
        let frames = build_metadata_frames_from_oamd(
            &oamd,
            1000,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );
        assert!(frames.is_empty());
        assert_eq!(warnings.unsupported_obj_info_blocks.count(), 1);
    }

    #[test]
    fn empty_block_update_info_is_counted_per_frame() {
        let mut oamd = usable();
        element(&mut oamd).md_update_info.block_update_info.clear();
        assert_counted_per_frame(&oamd, |w| w.unsupported_obj_info_blocks.count());
        let mut declared = None;
        let mut warnings = OamdWarnings::default();
        #[cfg(feature = "bridge-perf")]
        let mut perf = crate::perf::PerfStats::default();
        let frames = build_metadata_frames_from_oamd(
            &oamd,
            1000,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );
        assert!(frames.is_empty());
        assert_eq!(warnings.unsupported_obj_info_blocks.count(), 1);
    }

    #[test]
    fn a_bed_assignment_count_other_than_one_is_counted_per_frame() {
        let mut oamd = usable();
        oamd.program_assignment.bed_assignment.clear();
        assert_counted_per_frame(&oamd, |w| w.unsupported_bed_assignments.count());
    }

    #[test]
    fn isf_objects_are_counted_per_frame() {
        let mut oamd = usable();
        oamd.program_assignment.num_isf_objects = 4;
        assert_counted_per_frame(&oamd, |w| w.unsupported_isf_objects.count());
    }

    #[test]
    fn missing_object_data_is_counted_per_frame() {
        let mut oamd = usable();
        oamd.object_count = 3;
        assert_counted_per_frame(&oamd, |w| w.missing_object_data.count());
    }

    #[test]
    fn empty_object_data_blocks_are_counted_per_frame() {
        let mut oamd = usable();
        element(&mut oamd).object_data[1].clear();
        assert_counted_per_frame(&oamd, |w| w.empty_object_blocks.count());
    }

    #[test]
    fn a_bed_object_past_the_bed_assignment_is_counted_per_frame() {
        let mut oamd = usable();
        element(&mut oamd).object_data[1][0].b_object_in_bed_or_isf = true;
        assert_counted_per_frame(&oamd, |w| w.bed_index_out_of_range.count());
    }

    #[test]
    fn truehd_metadata_frame_sample_pos_matches_dynamic_events() {
        let mut oamd = usable();
        oamd.evo_sample_offset = 8;
        let elem = element(&mut oamd);
        elem.md_update_info.sample_offset = 40;
        elem.md_update_info.block_update_info[0].ramp_duration = 128;
        elem.object_data[0][0].object_basic_info.object_gain = -6;
        elem.object_data[1][0].object_basic_info.object_gain = -3;

        let frame_start = 2000;
        let evo_base = frame_start + oamd.evo_sample_offset;
        let mut declared = None;
        let mut warnings = OamdWarnings::default();
        #[cfg(feature = "bridge-perf")]
        let mut perf = crate::perf::PerfStats::default();
        let frames = build_metadata_frames_from_oamd(
            &oamd,
            evo_base,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );

        assert_eq!(frames.len(), 1);
        let meta = &frames[0];
        assert_eq!(meta.sample_pos, 2048);
        assert_eq!(meta.ramp_duration, 128);
        assert_eq!(meta.channel_gains.len(), 1);
        assert_eq!(meta.channel_gains[0].channel, 0);
        assert_eq!(meta.channel_gains[0].gain_db, -6);
        assert_eq!(meta.events.len(), 1);
        assert_eq!(meta.events[0].sample_pos, meta.sample_pos);
        assert_eq!(meta.events[0].ramp_duration, 128);
        assert_eq!(meta.events[0].gain_db, -3);
    }

    #[test]
    fn block_offset_factor_bits_shifts_sample_pos_by_32_samples_per_unit() {
        for (factor, expected_shift) in [(0u8, 0u64), (1, 32), (10, 320)] {
            let mut oamd = usable();
            oamd.evo_sample_offset = 8;
            let elem = element(&mut oamd);
            elem.md_update_info.sample_offset = 40;
            elem.md_update_info.block_update_info[0].block_offset_factor_bits = factor;
            elem.md_update_info.block_update_info[0].ramp_duration = 64;

            let evo_base = 2000 + oamd.evo_sample_offset;
            let mut declared = None;
            let mut warnings = OamdWarnings::default();
            #[cfg(feature = "bridge-perf")]
            let mut perf = crate::perf::PerfStats::default();
            let frames = build_metadata_frames_from_oamd(
                &oamd,
                evo_base,
                &mut declared,
                &mut warnings,
                #[cfg(feature = "bridge-perf")]
                &mut perf,
            );

            assert_eq!(frames.len(), 1);
            let expected_pos = 2048 + expected_shift;
            assert_eq!(frames[0].sample_pos, expected_pos);
            assert_eq!(frames[0].events.len(), 1);
            assert_eq!(frames[0].events[0].sample_pos, expected_pos);
            assert_eq!(total(&warnings), 0);
        }
    }

    #[test]
    fn multi_block_truehd_oamd_emits_one_frame_per_block_with_single_shot_declaration() {
        let mut bed_b0 = ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        };
        bed_b0.object_basic_info.object_gain = -6;
        let mut bed_b1 = ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        };
        bed_b1.object_basic_info.object_gain = -2;
        let mut bed_b2 = ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        };
        bed_b2.object_basic_info.object_gain = 0;

        let mut dyn_b0 = ObjectInfoBlock::default();
        dyn_b0.object_basic_info.object_gain = -9;
        dyn_b0.object_render_info.pos3d = [0.0, 0.0, 0.0];
        let mut dyn_b1 = ObjectInfoBlock::default();
        dyn_b1.object_basic_info.object_gain = -4;
        dyn_b1.object_render_info.pos3d = [0.5, 0.5, 0.25];
        let mut dyn_b2 = ObjectInfoBlock::default();
        dyn_b2.object_basic_info.object_gain = -1;
        dyn_b2.object_render_info.pos3d = [1.0, 1.0, 1.0];

        let oamd = ObjectAudioMetadataPayload {
            object_count: 2,
            evo_sample_offset: 8,
            program_assignment: ProgramAssignment {
                bed_assignment: vec![BedAssignment::with_lfe_only()],
                ..Default::default()
            },
            object_element: Some(ObjectElement {
                md_update_info: MDUpdateInfo {
                    sample_offset: 16,
                    num_obj_info_blocks: 3,
                    block_update_info: vec![
                        BlockUpdateInfo {
                            block_offset_factor_bits: 0,
                            ramp_duration: 64,
                            ..Default::default()
                        },
                        BlockUpdateInfo {
                            block_offset_factor_bits: 4,
                            ramp_duration: 128,
                            ..Default::default()
                        },
                        BlockUpdateInfo {
                            block_offset_factor_bits: 10,
                            ramp_duration: 256,
                            ..Default::default()
                        },
                    ],
                },
                object_data: vec![vec![bed_b0, bed_b1, bed_b2], vec![dyn_b0, dyn_b1, dyn_b2]],
                ..Default::default()
            }),
            ..Default::default()
        };

        let evo_base = 1000 + oamd.evo_sample_offset;
        let mut declared = None;
        let mut warnings = OamdWarnings::default();
        #[cfg(feature = "bridge-perf")]
        let mut perf = crate::perf::PerfStats::default();
        let frames = build_metadata_frames_from_oamd(
            &oamd,
            evo_base,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );

        assert_eq!(total(&warnings), 0);
        assert_eq!(frames.len(), 3);

        // Single-shot object_channels declaration on block 0 only.
        assert_eq!(frames[0].object_channels.len(), 1);
        assert_eq!(frames[0].object_channels[0].id, 10);
        assert_eq!(frames[0].object_channels[0].channel, 1);
        assert!(frames[1].object_channels.is_empty());
        assert!(frames[2].object_channels.is_empty());

        // Block 0: base(1008) + sample_offset(16) + 32*0 = 1024
        assert_eq!(frames[0].sample_pos, 1024);
        assert_eq!(frames[0].ramp_duration, 64);
        assert_eq!(frames[0].channel_gains[0].gain_db, -6);
        assert_eq!(frames[0].events[0].sample_pos, 1024);
        assert_eq!(frames[0].events[0].ramp_duration, 64);
        assert_eq!(frames[0].events[0].gain_db, -9);
        assert_eq!(frames[0].events[0].pos, [-1.0, 1.0, 0.0]);

        // Block 1: base(1008) + sample_offset(16) + 32*4 = 1152
        assert_eq!(frames[1].sample_pos, 1152);
        assert_eq!(frames[1].ramp_duration, 128);
        assert_eq!(frames[1].channel_gains[0].gain_db, -2);
        assert_eq!(frames[1].events[0].sample_pos, 1152);
        assert_eq!(frames[1].events[0].ramp_duration, 128);
        assert_eq!(frames[1].events[0].gain_db, -4);
        assert_eq!(frames[1].events[0].pos, [0.0, 0.0, 0.25]);

        // Block 2: base(1008) + sample_offset(16) + 32*10 = 1344
        assert_eq!(frames[2].sample_pos, 1344);
        assert_eq!(frames[2].ramp_duration, 256);
        assert_eq!(frames[2].channel_gains[0].gain_db, 0);
        assert_eq!(frames[2].events[0].sample_pos, 1344);
        assert_eq!(frames[2].events[0].ramp_duration, 256);
        assert_eq!(frames[2].events[0].gain_db, -1);
        assert_eq!(frames[2].events[0].pos, [1.0, -1.0, 1.0]);

        // A second identical payload emits empty object_channels on every block.
        let second = build_metadata_frames_from_oamd(
            &oamd,
            evo_base + 1536,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );
        assert_eq!(second.len(), 3);
        assert!(second.iter().all(|f| f.object_channels.is_empty()));
    }

    #[test]
    fn truncated_block_update_info_and_object_blocks_do_not_panic() {
        // Case 1: num_obj_info_blocks = 2, but block_update_info has only 1 entry.
        let mut oamd = usable();
        let elem = element(&mut oamd);
        elem.md_update_info.num_obj_info_blocks = 2;
        elem.md_update_info.block_update_info[0].block_offset_factor_bits = 1;
        elem.object_data[0].push(ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        });
        elem.object_data[1].push(ObjectInfoBlock::default());

        let mut declared = None;
        let mut warnings = OamdWarnings::default();
        #[cfg(feature = "bridge-perf")]
        let mut perf = crate::perf::PerfStats::default();
        let frames = build_metadata_frames_from_oamd(
            &oamd,
            500,
            &mut declared,
            &mut warnings,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );
        assert_eq!(frames.len(), 1);
        assert_eq!(frames[0].sample_pos, 532);
        assert_eq!(total(&warnings), 0);

        // Case 2: 2 block_update_info entries, but dynamic object only has 1 block.
        let mut oamd2 = usable();
        let elem2 = element(&mut oamd2);
        elem2.md_update_info.num_obj_info_blocks = 2;
        elem2
            .md_update_info
            .block_update_info
            .push(BlockUpdateInfo {
                block_offset_factor_bits: 2,
                ramp_duration: 64,
                ..Default::default()
            });
        elem2.object_data[0].push(ObjectInfoBlock {
            b_object_in_bed_or_isf: true,
            ..Default::default()
        });
        // elem2.object_data[1] intentionally still has only 1 block.

        let mut warnings2 = OamdWarnings::default();
        let frames2 = build_metadata_frames_from_oamd(
            &oamd2,
            500,
            &mut declared,
            &mut warnings2,
            #[cfg(feature = "bridge-perf")]
            &mut perf,
        );
        assert_eq!(frames2.len(), 2);
        assert_eq!(frames2[0].events.len(), 1);
        assert!(frames2[1].events.is_empty());
        assert_eq!(frames2[1].channel_gains.len(), 1);
        assert_eq!(warnings2.empty_object_blocks.count(), 1);
    }
}
