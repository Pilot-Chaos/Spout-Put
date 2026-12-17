# Spout Put Receiver — Deferred Features

Living list of receiver features deliberately left out of 0.3.0. Each entry gives the reason and the
trigger that would justify picking it up. Product scope decisions stay with the user.

| Feature | Why deferred | Pick-up trigger |
| --- | --- | --- |
| Mixdown / monitor bus | Duplicates Streamlabs' own mixer; ~400–600 LOC plus IPC and clock alignment. Per-card Application Audio Capture covers the common case. | Users ask for one OBS audio source, or per-card app capture proves unreliable on older Windows builds. |
| In-app preview | Preview frames over IPC would bloat the compact worker; users see the Spout source in Streamlabs. | A parent-side Spout receive on hover is cheap enough to add without touching workers. |
| Premultiplied output option | Straight alpha is correct for Streamlabs `Default`, which is the documented setup. | A supported Streamlabs/OBS build requires premultiplied input, proven by the P0 fixture. |
| Strict publisher ack gating | Gating packed frames would break existing OBS Browser Source + shader users. Sender stays unconditional. | The public VDO.Ninja frontend ships packed-alpha, or browser compatibility stops mattering. |
| `alpha_meta` version negotiation | The sibling object is inert today; no consumer depends on the extra fields. | A second receiver or the VDO.Ninja web client wants richer layout/range metadata. |
| Dual-track VP9 alpha | VP9 is software-encode only and does not ship; the new path is packed single-track. | Never for the shipping product; only if a legacy partner cannot send packed. |
| General VP9 receive | Removed from scope; no hardware encode and no shipping sender path. | Reconsidered only if a required external sender is VP9-only. |
| In-app one-click scene setup | Streamlabs' JSON-RPC API is internal and unversioned; 0.3.0 ships manual setup plus an opt-in external helper with dry-run. | The API becomes versioned/stable, or Streamlabs exposes a supported plugin API. |
| Adaptive buffer auto-tuning | 0.3.0 ships a measured manual per-card/global buffer; automatic tuning needs stable runtime telemetry first. | Per-stream late-drop and decode-time data are stable enough to drive a control loop. |
| Per-stream transforms (crop, scale, flip, opacity) | Streaming software already does this; the receiver is not a compositor. | Never in the receiver; handled by Streamlabs/OBS. |
| Software decode fallback | The product targets hardware decode; software decode would wreck the CPU budget. | A GPU without any supported hardware decoder must be supported, with an explicit warning. |
| Async Media Foundation decoder pump | 0.3.0 accepts only synchronous D3D11-aware MFTs; built-in async D3D11-aware decoders fall back to FFmpeg D3D11VA. The event pump (NeedInput/HaveOutput) is a focused follow-up. | A machine exposes only an async D3D11-aware MFT and FFmpeg D3D11VA is unavailable or slower, or MF-first becomes a hard requirement. |
| Multi-GPU selection | One device is assumed; D3D11 device selection adds complexity for a rare setup. | Users report decode landing on the wrong GPU in hybrid laptops. |
| Auto-activate on launch | Deliberately excluded; scheduled collabs are not daily. Per-card auto-start toggle is the opt-in. | Users ask for session restore after reboot. |
| Receive-side benchmark report | Needs the feature to exist first; send-side benchmark is already published. | After P1, publish a receive latency/CPU benchmark alongside the existing 30-minute benchmark. |
