//! Fortnite mod: an outside push on the skater (launch pads, bouncers, gusts of wind).
//!
//! Skate 3 has no such object, so this is host code, and it does nothing unless the mod asks for a push.
//! It runs between state selection and the state's update, where the game changes states itself. The push
//! changes the speed of the skater's bodies; where the current state would hold the skater to the ground, to
//! a rail or to a planned flight, it also enters the game's own air state, which then does the rest.
use super::*;
use skate_core::{math::Vector3, physics::board::BodyId};

/// A push waiting for the next tick. Skate space (Y up), metres per second.
#[derive(Clone, Copy, Debug)]
pub(crate) struct LaunchRequest {
    pub velocity: [f32; 3],
    /// The push replaces the skater's own speed (true) or adds to it (false).
    pub replace_horizontal: bool,
    pub replace_vertical: bool,
    /// Ticks spent waiting for a state that cannot be pushed to end.
    pub waited: u32,
}

/// What a push did, for the log.
#[derive(Clone, Copy, Debug)]
pub(crate) struct LaunchReport {
    pub from: PhysicalStateId,
    pub to: PhysicalStateId,
    pub before: [f32; 3],
    pub after: [f32; 3],
}

/// Half a second: standing up on the board or a teleport take a few ticks.
const LONGEST_WAIT: u32 = 30;

pub(crate) fn apply_launch(physics: &mut GamePhysics, skater: &mut SkaterRuntime) -> Result<(), String> {
    let Some(mut request) = skater.launch.take() else {
        return Ok(());
    };
    let from = skater.player_state.current();
    if matches!(
        from,
        PhysicalStateId::Sleeping | PhysicalStateId::Teleporting | PhysicalStateId::LandingOnDeck
    ) {
        request.waited += 1;
        if request.waited < LONGEST_WAIT {
            skater.launch = Some(request);
        }
        return Ok(());
    }
    let bailed = from == PhysicalStateId::WipeoutGround;
    let on_foot = matches!(
        from,
        PhysicalStateId::BipedGround | PhysicalStateId::BipedAir | PhysicalStateId::OffBoardPushing
    );
    let on_board = !bailed && !on_foot;
    if on_board && from != PhysicalStateId::PhysicsAir {
        // First, because leaving the ground may write the board's speed itself (Exit82D37B20, in a jump).
        transition::set(physics, skater, PhysicalStateId::PhysicsAir)?;
    }
    // The skater's own speed: the deck's on the board, the body's centre of mass off it.
    let before: [f32; 3] = if on_board {
        let v = physics.board.bodies()[BodyId::Deck.index()].rates.linear_velocity;
        [v.x, v.y, v.z]
    } else {
        let v = skater.player_input.processed.vectors_544_560_592_608[3];
        std::array::from_fn(|i| f32::from_bits(v[i]))
    };
    let replace = [request.replace_horizontal, request.replace_vertical, request.replace_horizontal];
    let after: [f32; 3] =
        std::array::from_fn(|i| if replace[i] { request.velocity[i] } else { before[i] + request.velocity[i] });
    let push: [f32; 3] = std::array::from_fn(|i| after[i] - before[i]);
    if !push.iter().all(|v| v.is_finite()) {
        return Err("a launch with a non-finite speed".into());
    }

    // The same push for every part: how they move against each other (spins, the pose) stays.
    let add = |v: &mut Vector3| {
        v.x += push[0];
        v.y += push[1];
        v.z += push[2];
    };
    for body in skater.skeleton.bodies_mut().iter_mut() {
        add(&mut body.rates.linear_velocity);
    }
    // Off the board it comes along in the hand, or stays where it lies (Processed2484 bit0, or after a bail).
    let carried = on_foot && skater.player_input.processed.flags_2484 & 1 == 0;
    if on_board || carried {
        for body in physics.board.bodies_mut().iter_mut() {
            add(&mut body.rates.linear_velocity);
        }
    }
    // This tick's input was read before the push: the state's update below has to see the new speed.
    let p = &mut skater.player_input.processed;
    let mut vectors = vec![&mut p.vectors_544_560_592_608[3]];
    if on_board {
        vectors.push(&mut p.vectors_400_416[0]);
    }
    for v in vectors {
        for i in 0..3 {
            v[i] = (f32::from_bits(v[i]) + push[i]).to_bits();
        }
    }
    for i in 0..3 {
        skater.animated_skeleton.motion.velocity_world[i] += push[i];
    }

    if bailed {
        // Wipeout300's update cuts a sudden upward speed down to 5 m/s, and holds a body that came to rest.
        let state = &mut skater.wipeout_state.state;
        for i in 0..3 {
            state.velocity[i] = after[i];
        }
        (state.slow, state.over, state.settled_time) = (false, false, 0.);
    } else if on_foot {
        if from == PhysicalStateId::BipedAir {
            super::super::biped_air::exit(skater);
            super::super::biped_air::enter(physics, skater)?;
        } else {
            transition::set(physics, skater, PhysicalStateId::BipedAir)?;
        }
        super::super::biped_air::launch(physics, skater, after)?;
    } else {
        // Enter (again) with the new speed, and with a fresh landing prediction: one made before the push,
        // or the correction for a jump made just before it, would steer the skater along the old path.
        skater.player_state.post.jump_fix_frames = 1000;
        skater.trajectory.selector.cancel_pending();
        skater.trajectory.selector.reset();
        super::super::air_phase::enter(physics, skater)?;
    }
    skater.launch_report = Some(LaunchReport { from, to: skater.player_state.current(), before, after });
    Ok(())
}
