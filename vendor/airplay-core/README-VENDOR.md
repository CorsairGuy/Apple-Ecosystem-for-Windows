# AirPlay receiver core, vendored

Source: `https://github.com/CorsairGuy/AirPlay`, revision
`7b55b2f177df94840a730db70ef9f5230ac53ae4` (`Honour the NAL length declared by
sender video config`), copied from a Cargo checkout of that revision.

Why it is here: the event-channel diagnostics and the read side of that channel
live in `services/media/src/rx.rs`. Keeping them only in `~/.cargo/git/checkouts`
would mean the application builds from whatever a cache happens to hold, and a
`cargo clean` would silently drop the work.

What was changed compared with the upstream tree:

* every member manifest had its `workspace = true` inheritance written out
  (version, edition, rust-version, license, repository and the dependency
  table), and the nested `Cargo.toml` that made this a workspace of its own was
  removed. A path dependency cannot inherit from a workspace that is not the one
  being built, so the crates are now plain members of the application workspace
  and keep their own edition.
* `services/media/src/rx.rs`: the event channel now reads, decrypts and parses
  what the sender sends instead of discarding the bytes (see the comment on
  `start_events`).
* the diagnostics added while investigating the mirroring session: the `SETUP`
  reply, the shared-secret state and the event-port decision.

Nothing else was edited. `vendor/ffmpeg-sys-next` is not copied here; the
application workspace already patches that crate.
