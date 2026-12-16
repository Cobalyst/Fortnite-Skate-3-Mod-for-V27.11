//! Skate 3's physics-side audio publication, for the Fortnite mod's port of the skater/board audio
//! layer. Retail TU3: FillAudio 0x8274F410 (audio PhysOut bundle 10) with helpers 0x8274FAE0 (board
//! side slip), 0x8274FCA0 (wheel touchdowns), 0x8274FE90 (grind contact latch), 0x8274FF60 (body
//! region block, four-frame maximum), the skeleton collision publisher 0x82BAD9F0 (region audio
//! force) and the per-skater record fill 0x8277E688 (flag bits the audio layer reads).
//! Only fields the ported sounds consume are produced; every value follows the retail formula.
use super::{GamePhysics, SkaterRuntime};
use skate_core::physics::{board::BodyId, filtered_state::FilteredCategory};

/// What the mod's audio port reads each frame (mirrors the retail per-skater record fields).
#[derive(Clone, Copy, Debug, Default)]
pub struct AudioFrame {
    pub tick: u64,
    /// Record 0x94 bit31 (Air+438): air category (200..299) and no wheel in contact.
    pub air: bool,
    /// Record 0x94 bit25 (Audio+0xD0): grind category (400), or state 701 with Grinds+323.
    pub grinding: bool,
    /// Record 0x94 bit24: a trick is current (Tricks+0x98 != -1).
    pub trick_active: bool,
    /// Current trick: the scoring identifier index (-1 none). The mod reads the trick table's
    /// audio fields for it.
    pub trick_id: i32,
    /// Record 0x98 bit5: State byte 80 (processed flags2484 bit21).
    pub state_flag_80: bool,
    /// Record 0x78: Air+0xB0, time in the air state.
    pub airtime: f32,
    /// Record 0x84 as the audio layer keeps it (obj+0x1D4): the pop strength (Audio+0x18) of the
    /// last tick with Air+440 (flags2468 bit22, the animation's "jump" moment).
    pub pop_strength: f32,
    /// Record 0x68: Motion+0xA4, board ground speed.
    pub ground_speed: f32,
    /// Audio+0x44..0x47 / +0x34..0x40: wheel touchdown flags and strengths.
    pub wheel_flag: [bool; 4],
    pub wheel_impact: [f32; 4],
    /// Audio+0x1C / +0x20 / +0x28: grind contact family, impact speed, audio surface (latched).
    pub grind_family: i32,
    pub grind_force: f32,
    pub grind_surface: i32,
    /// Audio+0x14 / +0x10: board side slip and its rise.
    pub side_slip: f32,
    pub side_slip_rise: f32,
    /// Audio+0x5C block (record 0x140): region audio force (max of the last four frames),
    /// tangent speed and material (0 none, else material+1), and the group stats.
    pub region_force: [f32; 8],
    pub region_tangent: [f32; 8],
    pub region_material: [u32; 8],
    pub skater_force: f32,
    pub group_8_force: f32,
    /// State bundle bytes the board audio reads (record 0x94 bits 28/27/30/29, 0xA0 bit31, 0x94
    /// bit26): bit0 = State52, bit1 = State54, bit2 = State55 (landing family), bit3 = State56,
    /// bit4 = State57, bit5 = State60 (manual balance).
    pub state_flags: u8,
    /// Collision wheel_count_0 (record 0x98 bits 20..22 -> audio obj +0xC8).
    pub wheel_count: u8,
    /// |Reckoning+0x10| (record 0x20 -> audio obj +0x60): physical centre-of-mass speed.
    pub com_speed: f32,
    /// Ground+0x108 (processed+0xA74, -Turn): the carve weight's steering factor.
    pub carve_turn: f32,
    /// Motion+0xB8 (board+0x100): truck steering deck tilt (squeak trigger).
    pub deck_tilt: f32,
    /// Audio+0 z: deck-local angular velocity about the deck's At axis (Motion+0x40 in deck space).
    pub deck_roll_rate: f32,
    /// Skeleton bytes 600 / 601 (record 0x94 bits 7 / 6 -> audio obj +0x267 / +0x268): each foot
    /// within the deck box. bit0 = 600, bit1 = 601.
    pub feet_on_deck: u8,
    /// Wheel world positions (skate space, metres): the seam grid samples x and z.
    pub wheel_position: [[f32; 3]; 4],
    /// Audio obj +0x30C (record 0x9C bits 5..6, record filler 0x8277F5D0): the deck scraping the
    /// ground in a wipeout or off the board. 1 = upside down (deck up . ground normal < -0.9),
    /// 2 = on its side (|dot| < 0.1), 0 = none.
    pub board_slide: u8,
}

pub(crate) struct AudioOutput {
    /// physics_collision field @0xA4 (Hash_1430BD50F0A33475): region audio force scale.
    region_scale: f32,
    /// board audio (C26949FC "default") 3D399FE04952B425: wheel touchdown speed scale.
    wheel_scale: f32,
    /// side slip (C1831BDB / BA9837A6CF4C26ED): 56D931D202881C2D, E6C3FFE8AA70F944.
    slip_scale: f32,
    slip_offset: f32,
    wheel_prev_contact: [bool; 4],
    wheel_prev_velocity: [[f32; 3]; 4],
    wheel_air_frames: [i32; 4],
    wheel_flag: [bool; 4],
    wheel_impact: [f32; 4],
    slip_ring: [f32; 4],
    slip_index: usize,
    slip_average: f32,
    region_ring: [[f32; 8]; 4],
    region_index: usize,
    grind_family: i32,
    grind_surface: i32,
    grind_force: f32,
    pop_strength: f32,
    pub frame: AudioFrame,
}

impl AudioOutput {
    pub fn load(data: &skate_data::collections::Collections) -> Self {
        let f = |class: &str, key: &str, name: &str, fallback: f32| data.float(class, key, name).unwrap_or(fallback);
        Self {
            region_scale: f("physics_collision", "default", "Hash_1430BD50F0A33475", 10.0),
            wheel_scale: f("Hash_C26949FCB638A2CA", "default", "Hash_3D399FE04952B425", 9.0),
            slip_scale: f("Hash_C1831BDB6CB1B1EA", "Hash_BA9837A6CF4C26ED", "Hash_56D931D202881C2D", 45.0),
            slip_offset: f("Hash_C1831BDB6CB1B1EA", "Hash_BA9837A6CF4C26ED", "Hash_E6C3FFE8AA70F944", -0.75),
            wheel_prev_contact: [false; 4],
            wheel_prev_velocity: [[0.0; 3]; 4],
            wheel_air_frames: [0; 4],
            wheel_flag: [false; 4],
            wheel_impact: [0.0; 4],
            slip_ring: [0.0; 4],
            slip_index: 0,
            slip_average: 0.0,
            region_ring: [[0.0; 8]; 4],
            region_index: 0,
            grind_family: 0,
            grind_surface: 0,
            grind_force: 0.0,
            pop_strength: 0.0,
            frame: AudioFrame::default(),
        }
    }

    pub fn update(&mut self, tick: u64, physics: &GamePhysics, skater: &SkaterRuntime) {
        let p = &skater.player_input.physical;
        let processed = &skater.player_input.processed;
        let ground = &physics.riding.ground;
        let bodies = physics.board.bodies();
        let mut out = AudioFrame { tick, trick_id: -1, ..AudioFrame::default() };

        // Air+438 (0x82D8C934..C96C): air category and no board contact.
        let category = p.state.category_12;
        out.air = (200..300).contains(&category) && ground.wheel_contact_count == 0;
        // Audio+0xD0 (0x8274FE90).
        out.grinding = category == 400 || (p.state.state_16 == 701 && p.grinds.flag_323 != 0);
        out.state_flag_80 = processed.flags_2484 & (1 << 21) != 0;
        out.airtime = p.air.time_in_state_176;
        out.ground_speed = p.skateboard.scalar_164;

        // Pop strength (0x8274F410): |Air+0x70| capped (2.65 -> 1.0) else scaled by 1/2.65.
        let jump = p.air.jump_velocity_delta_112.map(f32::from_bits);
        let speed = (jump[0] * jump[0] + jump[1] * jump[1] + jump[2] * jump[2]).sqrt();
        let pop = if speed > 2.65 { 1.0 } else { speed * f32::from_bits(0x3EC1_3521) };
        if processed.flags_2468 & (1 << 22) != 0 {
            self.pop_strength = pop;
        }
        out.pop_strength = self.pop_strength;

        // Current trick (Tricks+0x98): the animation's trick descriptor, as the scorer resolves it.
        let score = &skater.animation.motion.score_packet;
        if let Some(name) = score.trick_names.first.or_else(|| score.grab.map(|g| g.0))
            && let Some(d) = skater.scoring.data.by_name(name)
        {
            out.trick_id = d.metadata.id as i32;
            out.trick_active = true;
        }

        // Wheel touchdowns (0x8274FCA0): a wheel back in contact after more than five frames off
        // the ground; strength = |contact normal . previous wheel velocity| / scale.
        for w in 0..4 {
            let part = &ground.parts[w];
            let contact = part.in_contact;
            if !self.wheel_prev_contact[w] && self.wheel_air_frames[w] > 5 {
                self.wheel_flag[w] = false;
            }
            if contact && !self.wheel_prev_contact[w] && self.wheel_air_frames[w] > 5 {
                let n = part.normal;
                let v = self.wheel_prev_velocity[w];
                let d = (n.x * v[0] + n.y * v[1] + n.z * v[2]).abs();
                self.wheel_impact[w] = (d / self.wheel_scale).min(1.0);
                self.wheel_flag[w] = true;
            }
            self.wheel_prev_contact[w] = contact;
            let lv = bodies[w].rates.linear_velocity;
            self.wheel_prev_velocity[w] = [lv.x, lv.y, lv.z];
            self.wheel_air_frames[w] = if contact { 0 } else { self.wheel_air_frames[w] + 1 };
        }
        out.wheel_flag = self.wheel_flag;
        out.wheel_impact = self.wheel_impact;

        // Board side slip (0x8274FAE0).
        if ground.wheel_contact_count > 0 {
            let deck = physics.board.part_transforms()[BodyId::Deck.index()].basis;
            let side = deck.columns[0];
            let v = bodies[BodyId::Deck.index()].rates.linear_velocity;
            let lateral = (side[0] * v.x + side[1] * v.y + side[2] * v.z).abs();
            out.side_slip = ((lateral - self.slip_offset).max(0.0) / self.slip_scale).min(1.0);
            self.slip_ring[self.slip_index] = lateral;
            let average = self.slip_ring.iter().sum::<f32>() * 0.25;
            out.side_slip_rise = (average - self.slip_average).max(0.0);
            self.slip_average = average;
            self.slip_index = (self.slip_index + 1) % 4;
        }

        // Grind contact latch (0x8274FE90): on Grinds+316 latch the family and audio surface;
        // the impact speed when positive.
        if p.grinds.grinding_316 != 0 {
            self.grind_family = p.grinds.words_136_140[0] as i32;
            self.grind_surface = p.grinds.audio_surface_216 as i32;
        }
        if p.grinds.impact_speed_128 > 0.0 {
            self.grind_force = p.grinds.impact_speed_128;
        }
        out.grind_family = self.grind_family;
        out.grind_force = self.grind_force;
        out.grind_surface = self.grind_surface;

        // Skeleton region block (0x82BAD9F0 final loop + 0x8274FF60).
        let feedback = &skater.collision_feedback;
        let record = &skater.skeleton.record;
        let weights = &skater.skeleton.definition.animation_masses.part_weights;
        let mut forces = [0.0f32; 8];
        for (i, region) in feedback.regions.iter().enumerate() {
            match region.part {
                Some(part) if part < 24 => {
                    let dv = record.velocity_changes[part];
                    let n = region.normal;
                    let along = (dv[0] * n[0] + dv[1] * n[1] + dv[2] * n[2]).abs();
                    forces[i] = (along * weights[part] * self.region_scale).max(0.001).clamp(0.0, 1.0);
                    out.region_tangent[i] = region.tangent_speed;
                }
                _ => {
                    forces[i] = 0.0;
                    out.region_tangent[i] = 0.0;
                }
            }
            out.region_material[i] = region.material_flags;
        }
        self.region_ring[self.region_index] = forces;
        self.region_index = (self.region_index + 1) % 4;
        for i in 0..8 {
            out.region_force[i] = self.region_ring.iter().map(|r| r[i]).fold(0.0, f32::max);
        }
        let flags = &skater.player_state.state_flags;
        let bit = |offset: usize, b: u8| if flags[offset - 52] { 1u8 << b } else { 0 };
        out.state_flags = bit(52, 0) | bit(54, 1) | bit(55, 2) | bit(56, 3) | bit(57, 4) | bit(60, 5);
        out.wheel_count = ground.wheel_contact_count as u8;
        let com_velocity = p.reckoning.vector_16.map(f32::from_bits);
        out.com_speed = (com_velocity[0] * com_velocity[0] + com_velocity[1] * com_velocity[1]
            + com_velocity[2] * com_velocity[2]).sqrt();
        out.carve_turn = -skater.animation_input.fields.turn;
        out.deck_tilt = skater.ground.steering.deck_tilt;
        let transforms = physics.board.part_transforms();
        let at = transforms[BodyId::Deck.index()].basis.columns[2];
        let w = p.skateboard.vector_64.map(f32::from_bits);
        out.deck_roll_rate = at[0] * w[0] + at[1] * w[1] + at[2] * w[2];
        out.feet_on_deck = u8::from(p.skeleton.flag_600 != 0) | (u8::from(p.skeleton.flag_601 != 0) << 1);
        for w in 0..4 {
            let t = transforms[w].translation;
            out.wheel_position[w] = [t.x, t.y, t.z];
        }
        // Board slide: (State59 wiping, or an off-board state 500..599) with the deck in contact.
        // The record also needs a valid deck material (< 0x5E); Fortnite's ground always is one.
        {
            let wiping = skater.player_state.state_flags[59 - 52];
            let offboard = (500..600).contains(&p.state.state_16);
            if (wiping || offboard) && ground.parts[BodyId::Deck.index()].in_contact {
                let up = transforms[BodyId::Deck.index()].basis.columns[1];
                let n = p.ground.vector_80.map(f32::from_bits);
                let d = up[0] * n[0] + up[1] * n[1] + up[2] * n[2];
                out.board_slide = if d < -0.9 { 1 } else if d > -0.1 && d < 0.1 { 2 } else { 0 };
            }
        }
        out.skater_force = feedback.maximum_skater_force;
        out.group_8_force = feedback.maximum_group_8_force;

        self.frame = out;
    }
}

/// Scoring identifier (trick table key name) of a trick id from `AudioFrame::trick_id`.
pub fn trick_identifier(id: i32) -> &'static str {
    usize::try_from(id)
        .ok()
        .and_then(|i| skate_core::scoring::catalog::IDENTIFIERS.get(i))
        .map_or("", |entry| entry.0)
}

// ---------------------------------------------------------------------------------------------
// The raw inputs of Skate 3's own sound program.
//
// The retail per-skater physics output is 19 blocks ("bundles"). The game's audio filler 8274F410
// (every physics tick) and record filler 8277E688 (every frame) read them and turn them into what
// the sounds see. The mod runs those two original routines, so this publishes exactly the fields
// they read, untouched: which block, which offset, how many bytes. Addresses are those of the
// retail image the sound program comes from.

/// Where one value goes: block number, size in bytes (1, 2, 4) and offset in the block.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct SoundSlot {
    pub bundle: u8,
    pub size: u8,
    pub offset: u16,
}
pub const SOUND_VALUES: usize = 320;

/// One physics tick: the values in the order of `sound_layout`.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct SoundFrame {
    pub tick: u64,
    pub count: u32,
    pub values: [u32; SOUND_VALUES],
}
impl Default for SoundFrame {
    fn default() -> Self {
        Self { tick: 0, count: 0, values: [0; SOUND_VALUES] }
    }
}

/// Not a block of the game: the camera the sounds are heard from, the last twelve values of a frame
/// (right, up, forward, position in skate space; zeroes without a camera).
const CAMERA_SLOT: u8 = 0xff;
const CAMERA_VALUES: usize = 12;
impl SoundFrame {
    pub fn set_camera(&mut self, position: [f32; 3], forward: [f32; 3], up: [f32; 3]) {
        let n = self.count as usize;
        if n < CAMERA_VALUES || position.iter().chain(&forward).chain(&up).any(|v| !v.is_finite()) {
            return;
        }
        let (u, f) = (up, forward);
        let right = [u[1] * f[2] - u[2] * f[1], u[2] * f[0] - u[0] * f[2], u[0] * f[1] - u[1] * f[0]];
        for (to, v) in self.values[n - CAMERA_VALUES..n].iter_mut().zip(right.into_iter().chain(up).chain(forward).chain(position)) {
            *to = v.to_bits();
        }
    }
}

static LAYOUT: std::sync::OnceLock<Vec<SoundSlot>> = std::sync::OnceLock::new();

/// The places of `SoundFrame::values`; empty before the first tick of the first session.
pub fn sound_layout() -> &'static [SoundSlot] {
    LAYOUT.get().map_or(&[], Vec::as_slice)
}

/// Fortnite's own ground carries no Skate 3 surface: it sounds like the smooth concrete
/// (`concrete_polished`, audio surface 3) and has the seams of the retail "sidewalk" pattern (11).
/// Placed Skate 3 objects keep their own surface.
const FORTNITE_GROUND: u32 = 3 | 11 << 12;
fn surface(tag: u32) -> u32 {
    if tag & 0x7f == 0 { FORTNITE_GROUND | (tag & 0xf80) } else { tag }
}

struct Writer {
    slots: Vec<SoundSlot>,
    frame: SoundFrame,
    learn: bool,
}
impl Writer {
    fn push(&mut self, bundle: u8, offset: u16, size: u8, value: u32) {
        let i = self.frame.count as usize;
        if i >= SOUND_VALUES {
            return;
        }
        self.frame.values[i] = value;
        self.frame.count += 1;
        if self.learn {
            self.slots.push(SoundSlot { bundle, size, offset });
        }
    }
    fn w(&mut self, bundle: u8, offset: u16, value: u32) {
        self.push(bundle, offset, 4, value);
    }
    fn f(&mut self, bundle: u8, offset: u16, value: f32) {
        // A broken number would spread through the sounds' filters and stay there.
        self.push(bundle, offset, 4, if value.is_finite() { value.to_bits() } else { 0 });
    }
    fn b(&mut self, bundle: u8, offset: u16, value: bool) {
        self.push(bundle, offset, 1, u32::from(value));
    }
    fn v(&mut self, bundle: u8, offset: u16, value: [f32; 3]) {
        for (i, x) in value.into_iter().enumerate() {
            self.f(bundle, offset + 4 * i as u16, x);
        }
    }
    fn r(&mut self, bundle: u8, offset: u16, value: &[u32; 4]) {
        self.v(bundle, offset, [0, 1, 2].map(|i| f32::from_bits(value[i])));
    }
    fn v4(&mut self, bundle: u8, offset: u16, value: &[f32; 4]) {
        self.v(bundle, offset, [value[0], value[1], value[2]]);
    }
}
fn xyz(v: skate_core::math::Vector3) -> [f32; 3] {
    [v.x, v.y, v.z]
}
fn column(v: impl Into<[f32; 3]>) -> [f32; 3] {
    v.into()
}

pub(crate) struct SoundOutput {
    /// physics_collision field @0xA4 (Hash_1430BD50F0A33475): region audio force scale.
    region_scale: f32,
    /// 82BC99F0: a hand counts as on the board within this box around the deck.
    hand_box: [f32; 3],
    pub frame: SoundFrame,
}
impl SoundOutput {
    pub fn load(data: &skate_data::collections::Collections) -> Self {
        let f = |class: &str, key: &str, name: &str, fallback: f32| data.float(class, key, name).unwrap_or(fallback);
        let padding = data
            .words::<4>("physics_skeleton", "default", "Hash_A28E50D30B0506A4")
            .map_or([0.03, 0.03, 0.0, 0.0], |w| w.map(f32::from_bits));
        Self {
            region_scale: f("physics_collision", "default", "Hash_1430BD50F0A33475", 10.0),
            hand_box: [
                f("physicsdeck", "default", "DeckWidth", 0.2) * 0.5 + padding[0],
                padding[1],
                f("physicsdeck", "default", "DeckFrontEndSize", 0.15)
                    + f("physicsdeck", "default", "DeckMidLength", 0.5) * 0.5
                    + padding[2],
            ],
            frame: SoundFrame::default(),
        }
    }

    /// Every push below runs on every tick, in the same order: the layout is learnt once.
    pub fn update(&mut self, tick: u64, physics: &GamePhysics, skater: &SkaterRuntime) {
        let p = &skater.player_input.physical;
        let proc = &skater.player_input.processed;
        let ground = &physics.riding.ground;
        let bodies = physics.board.bodies();
        let parts = physics.board.part_transforms();
        let deck = BodyId::Deck.index();
        let skeleton = skater.skeleton.bodies();
        let record = &skater.skeleton.record;
        let feedback = &skater.collision_feedback;
        let state = &skater.player_state.state_flags;
        let flag = |offset: usize| state[offset - 52];
        let mut o = Writer {
            slots: Vec::new(),
            frame: SoundFrame { tick, ..SoundFrame::default() },
            learn: LAYOUT.get().is_none(),
        };

        // B0 Basic: the deck's transform, the same turned round when riding backwards
        // (Processed2468 bit20), the wheels.
        let basis = parts[deck].basis.columns.map(column);
        let reversed = proc.flags_2468 & (1 << 20) != 0;
        let turned = |v: [f32; 3]| if reversed { v.map(|x| -x) } else { v };
        o.v(0, 0x00, basis[0]);
        o.v(0, 0x10, basis[1]);
        o.v(0, 0x20, basis[2]);
        o.v(0, 0x30, xyz(parts[deck].translation));
        o.v(0, 0x40, turned(basis[0]));
        o.v(0, 0x50, basis[1]);
        o.v(0, 0x60, turned(basis[2]));
        o.v(0, 0x80, turned(basis[2]));
        o.v(0, 0x90, xyz(bodies[deck].rates.position));
        for w in 0..4 {
            o.v(0, 0xd0 + 16 * w as u16, xyz(bodies[w].rates.position));
        }

        // B1 Motion.
        o.r(1, 0x40, &p.skateboard.vector_64);
        o.r(1, 0x50, &p.skateboard.vector_80);
        o.f(1, 0xa4, p.skateboard.scalar_164);
        o.f(1, 0xb8, skater.ground.steering.deck_tilt);
        o.f(1, 0xc8, proc.scalar_2764);
        for w in 0..4 {
            o.v(1, 0xd0 + 16 * w as u16, xyz(bodies[w].rates.linear_velocity));
        }

        // B2 Air, with the pop, foot plant and hand plant outputs.
        let category = p.state.category_12;
        o.r(2, 0x70, &p.air.jump_velocity_delta_112);
        o.r(2, 0x90, &p.air.landing_normal_144);
        o.f(2, 0xb0, p.air.time_in_state_176);
        o.f(2, 0xb8, p.air.scalar_184);
        o.f(2, 0xc8, p.air.jump_height_200);
        o.w(2, 0xe0, surface(p.air.footplant_surface_224));
        o.w(2, 0xe4, surface(skater.handplant.audio_surface));
        o.b(2, 0x1b6, (200..300).contains(&category) && ground.wheel_contact_count == 0);
        o.b(2, 0x1b8, proc.flags_2468 & (1 << 22) != 0);
        o.b(2, 0x1c0, p.air.flag_448 != 0);
        o.b(2, 0x1c1, p.air.footplant_left_449 != 0);
        o.b(2, 0x1c2, p.air.footplant_right_450 != 0);
        o.b(2, 0x1c3, skater.handplant.ik_released);

        // B4 Grinds.
        o.f(4, 0x80, p.grinds.impact_speed_128);
        o.w(4, 0x88, p.grinds.words_136_140[0]);
        o.w(4, 0xd8, surface(p.grinds.audio_surface_216) & 0x7f);
        for (i, word) in p.grinds.animation_chromosome_268.into_iter().enumerate() {
            o.w(4, 0x10c + 4 * i as u16, word);
        }
        o.b(4, 0x13c, p.grinds.grinding_316 != 0);
        o.b(4, 0x143, p.grinds.flag_323 != 0);

        // B5 Skeleton: hips, head, feet, and how fast the limbs move against the body.
        o.v4(5, 0x20, &record.pose[1][3]);
        o.v4(5, 0x50, &record.pose[23][1]);
        o.v4(5, 0x70, &record.pose[19][3]);
        o.v4(5, 0x80, &record.pose[15][3]);
        o.v4(5, 0x90, &record.pose[15][3]);
        o.v4(5, 0xa0, &record.pose[19][3]);
        let feet = &skater.foot_physical.output;
        o.v4(5, 0xc0, &feet.local_velocity[0]);
        o.v4(5, 0xd0, &feet.local_velocity[1]);
        o.v4(5, 0xe0, &feet.world_velocity[0]);
        o.v4(5, 0xf0, &feet.world_velocity[1]);
        for (i, part) in [23, 20, 16].into_iter().enumerate() {
            o.v(5, 0x120 + 16 * i as u16, xyz(skeleton[part].rates.angular_velocity));
        }
        o.w(5, 0x204, 0);
        let com = p.reckoning.vector_16.map(f32::from_bits);
        for (i, part) in [17, 4, 21, 8].into_iter().enumerate() {
            let v = record.velocities[part];
            let d = [v[0] - com[0], v[1] - com[1], v[2] - com[2]];
            o.f(5, 0x230 + 4 * i as u16, (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]).sqrt());
        }
        o.b(5, 0x257, p.skeleton.over_599 != 0);
        o.b(5, 0x258, p.skeleton.flag_600 != 0);
        o.b(5, 0x259, p.skeleton.flag_601 != 0);
        for (i, limb) in [2, 3].into_iter().enumerate() {
            // 82BC99F0: the hand's animated place on the board lies within the box.
            let at = skater.foot_ik.state.frames[limb].board[3];
            o.b(5, 0x25a + i as u16, (0..3).all(|a| self.hand_box[a] > at[a] && at[a] > -self.hand_box[a]));
        }

        // B6 Collision: wheels, trucks and deck, then the eight body regions (82BAD9F0).
        let tag = |part: usize| ground.surface_tags[part].map_or(0, surface);
        o.w(6, 0x00, u32::from(ground.wheel_contact_count));
        for i in 0..3 {
            o.w(6, 0x04 + 4 * i, if ground.parts[4 + i as usize].in_contact { tag(4 + i as usize) & 0x7f } else { 0 });
        }
        o.w(6, 0x10, 0);
        let plate = &ground.parts[deck];
        let (mut scrape, mut press) = (0.0, 0.0);
        if plate.in_contact {
            let (n, v) = (xyz(plate.normal), xyz(plate.relative_velocity));
            let along = v[0] * n[0] + v[1] * n[1] + v[2] * n[2];
            let d = [0, 1, 2].map(|i| v[i] - n[i] * along);
            scrape = (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]).sqrt();
            let a = xyz(ground.accelerations[deck]);
            press = ((a[0] * n[0] + a[1] * n[1] + a[2] * n[2]).abs() * 0.00125).clamp(0.0, 1.0);
        }
        o.f(6, 0x14, scrape);
        o.f(6, 0x18, press);
        let weights = &skater.skeleton.definition.animation_masses.part_weights;
        let (mut force, mut tangent, mut material) = ([0.0f32; 8], [0.0f32; 8], [0u32; 8]);
        for (i, region) in feedback.regions.iter().enumerate() {
            if let Some(part) = region.part.filter(|&part| part < 24) {
                let (dv, n) = (record.velocity_changes[part], region.normal);
                let along = (dv[0] * n[0] + dv[1] * n[1] + dv[2] * n[2]).abs();
                force[i] = (along * weights[part] * self.region_scale).max(0.001).clamp(0.0, 1.0);
                tangent[i] = region.tangent_speed;
                material[i] = surface(region.material_flags) & 0x7f;
            }
        }
        for i in 0..8 {
            o.f(6, 0x50 + 4 * i as u16, force[i]);
        }
        for i in 0..8 {
            o.f(6, 0x70 + 4 * i as u16, tangent[i]);
        }
        for i in 0..8 {
            o.w(6, 0x90 + 4 * i as u16, material[i]);
        }
        o.b(6, 0xb0, feedback.specific[0].current);
        o.b(6, 0xb1, feedback.specific[1].current);
        o.f(6, 0xb4, feedback.maximum_group_8_force);
        o.f(6, 0xb8, feedback.maximum_skater_force);
        o.w(6, 0xbc, feedback.other_skater as u32);
        o.f(6, 0xc0, feedback.maximum_group_11_force);
        for w in 0..4 {
            o.b(6, 0xce0 + w as u16, ground.parts[w].in_contact);
        }
        for w in 0..4 {
            let part = &ground.parts[w];
            o.v(6, 0xd30 + 16 * w as u16, if part.in_contact { xyz(part.normal) } else { [0.0; 3] });
        }
        for w in 0..4 {
            o.w(6, 0xd70 + 4 * w as u16, tag(w) & 0x7f);
        }
        for w in 0..4 {
            o.w(6, 0xd80 + 4 * w as u16, tag(w) >> 12 & 15);
        }
        for i in 0..3 {
            o.b(6, 0xd91 + i, ground.parts[4 + i as usize].in_contact);
        }
        o.b(6, 0xd94, ground.collision_flags & (1 << 27) != 0);

        // B7 State.
        o.w(7, 0x0c, category);
        o.w(7, 0x10, p.state.state_16);
        for offset in [52, 54, 55, 56, 57, 59, 60, 66, 80, 81] {
            o.b(7, offset as u16, flag(offset));
        }

        // B8 Ground, B9 Reckoning.
        o.r(8, 0x50, &p.ground.vector_80);
        o.f(8, 0x108, -skater.animation_input.fields.turn);
        o.f(8, 0x12c, skater.animation_input.extra.jump_strength);
        o.r(9, 0x10, &p.reckoning.vector_16);
        o.r(9, 0x40, &p.reckoning.vector_64);

        // B13: what the animation announced; B15 Scoring: the current trick and the multiplier.
        let score = &skater.animation.motion.score_packet;
        for (offset, bit) in [(0x3b, 26), (0x3c, 25), (0x3d, 0), (0x3e, 23)] {
            o.b(13, offset, score.flags & (1 << bit) != 0);
        }
        let trick = score
            .trick_names
            .first
            .or_else(|| score.grab.map(|g| g.0))
            .and_then(|name| skater.scoring.data.by_name(name))
            .map_or(-1, |d| d.metadata.id as i32);
        o.w(15, 0x98, trick as u32);
        o.f(15, 0x38, skater.scoring.session.combo.multiplier);
        // Hall of Meat (bits 4 and 5 of the capabilities), and its bail scorer at work (82D83620): in a
        // wipeout, until the respawn is asked for. Retail already stops it when the respawn's countdown
        // starts (byte 68). That is three ticks earlier there, but here it can be in the middle of a
        // long fall (recovery.rs).
        o.w(15, 0xcc, p.scoring.capabilities_204);
        o.b(15, 0x3937, p.filtered_state_0 == FilteredCategory::Wipeout as u32 && !flag(69));

        // B16, B18 OffBoard: walking, carrying and dragging.
        o.w(16, 0x00, p.filtered_state_0);
        o.w(18, 0x34, surface(proc.left_surface_2596));
        o.w(18, 0x38, surface(proc.right_surface_2600));
        o.b(18, 0x130, p.off_board.flag_304 != 0);
        o.b(18, 0x132, p.off_board.flags_306_307[0] != 0);
        o.b(18, 0x133, p.off_board.flags_306_307[1] != 0);
        o.b(18, 0x135, proc.flags_2480 & (1 << 18) != 0);
        o.b(18, 0x136, proc.flags_2480 & (1 << 9) != 0);
        o.b(18, 0x137, p.off_board.flag_311 != 0);

        for i in 0..CAMERA_VALUES as u16 {
            o.w(CAMERA_SLOT, 4 * i, 0); // set_camera
        }

        if o.learn {
            let _ = LAYOUT.set(std::mem::take(&mut o.slots));
        }
        self.frame = o.frame;
    }
}
