# Architecture Plan

## Goal

Provide a strict "bridge-only" virtual ASIO endpoint:

- 130 output channels (written by DAW)
- 130 input channels (read by Renderer)
- direct, deterministic per-channel forwarding

## High-level components

1. **ASIO Driver Layer**
   - Implements ASIO driver lifecycle and callbacks
   - Owns channel metadata (count, names, sample type)
2. **Routing Core**
   - Lock-aware channel ringbuffers
   - One-to-one default mapping: `Out[n] -> In[n]`
3. **Clock/Buffer Domain**
   - Fixed block size per ASIO cycle
   - Sample rate propagated from host start config
4. **Diagnostics (minimal)**
   - xrun counters
   - start/stop transitions

## Why this architecture

- keeps audio transport logic testable without ASIO host
- isolates SDK/licensed code in one module
- makes channel scale (130) explicit in a central config

## Performance targets (initial)

- callback path avoids heap allocations
- no format conversion in real-time callback
- bounded lock scope, preallocated buffers only

## Risks

1. **Pro Tools and Dolby open semantics**
   - some ASIO hosts are single-client only
   - may require explicit multi-client model
2. **ASIO SDK licensing/distribution**
   - cannot redistribute SDK artifacts freely
3. **Timing/glitch behavior**
   - requires low-latency callback correctness on target machine

## Definition of done (MVP)

- appears in Pro Tools Playback Engine list
- appears in Dolby Atmos Renderer ASIO input selector
- stable pass-through for 130 channels over 10+ minute run
