# EsteriaCompanion

The link between the client and Esteria for Android's bottom-screen companion (map, bags, quest log on the
AYN Thor's second screen). Off unless the app starts the client with both variables:

- `ESTERIA_COMPANION_PORT`: the app's loopback port (1..65535). The client connects to `127.0.0.1` only.
- `ESTERIA_COMPANION_TOKEN`: 64 lowercase hex digits; the first frame of every connection carries it, and the
  app closes a connection that does not.

The client reconnects every 2 s while the app is not listening, and logs `ESTERIA_COMPANION waiting for the
app`, `connected` and `disconnected` to stderr (never the port or the token).

## Lua (game UI)

- `EsteriaCompanion_Send(text)` queues one message (at most 256 KiB) and returns whether a connection is up.
  The Esteria setup add-on (`_EsteriaControllerSetup/Companion.lua` in Esteria for Android) sends JSON snapshots.
- `EsteriaCompanion_IsConnected()`.
- Event `ESTERIA_COMPANION_COMMAND(text)`: one per command from the app, signalled on the main thread (up to 16
  a frame). Commands that arrive in the glue screens wait for the game UI.

## Textures

The app asks for a file under `Interface\` (`.blp` is added when the path has no extension; other extensions,
`..`, drive letters and control characters are refused). The main thread opens it with `CBLPFile` through the
client's own file layers, picks the largest mip no wider than the requested size, and returns B,G,R,A pixels.
Up to 4 textures are answered a frame.

## Frames

`u32 length` (big-endian, counting the type byte and the payload), `u8 type`, payload; at most 8 MiB.

| Direction | Type | Payload |
|---|---|---|
| client → app | `H` | `EC1 <token>` |
| client → app | `M` | UTF-8 text from `EsteriaCompanion_Send` |
| client → app | `X` | `u32 id`, `u16 width`, `u16 height`, `width*height*4` bytes B,G,R,A (`0`, `0`: not available) |
| app → client | `C` | UTF-8 command text |
| app → client | `T` | `u32 id`, `u16 max width`, path |
