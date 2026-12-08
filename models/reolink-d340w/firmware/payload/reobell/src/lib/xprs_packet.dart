/// The XPRS wire format: `key:value` fields separated by single spaces.
///
/// Specified in `docs/XPRS.md` sections 2 and 4. The whole format is one line
/// of text under 250 bytes, and design rule 2 asks that it stay readable
/// without a decoder:
///
/// ```
/// t:message f:X1QZ3N d:LISBOA ts:2026-08-08_14:26:40 m:net starts in ten minutes
/// ```
///
/// This is the only parser in `lib/`. Before it there were three partial ones —
/// `MeshCourier._take`, `MeshCustodyDelegate._urgOf` and a pair of inline
/// `substring` reads — each of which understood a different subset of the same
/// syntax.
library;

import 'dart:convert';

/// One parsed XPRS packet.
///
/// Fields keep their transmitted order, because the identifier (`xprs_id.dart`)
/// is a hash of the packet as written. Reordering a packet would change its
/// identity, so nothing here sorts, normalises or rewrites.
class XprsPacket {
  /// Fields in transmitted order. Duplicates are preserved: the format does not
  /// forbid them and dropping one silently would change the identifier.
  final List<MapEntry<String, String>> fields;

  const XprsPacket(this.fields);

  /// The largest a packet may be on any bearer (`docs/XPRS.md` section 2).
  static const int maxBytes = 250;

  /// A key is 1 to 16 characters, lowercase letters and digits, starting with a
  /// letter (`docs/XPRS.md` section 4).
  static final RegExp _key = RegExp(r'^[a-z][a-z0-9]{0,15}$');

  /// Parse one line of wire text, or null if it is not an XPRS packet.
  ///
  /// Tolerant by design rule 8: an unknown or malformed field is skipped
  /// without error, because a receiver that rejects a whole packet over one
  /// field it does not recognise cannot be forward-compatible. The only way to
  /// get null is for the packet not to be XPRS at all — no leading `t:`.
  static XprsPacket? parse(String wire) {
    if (!wire.startsWith('t:')) return null;

    final out = <MapEntry<String, String>>[];
    var i = 0;
    while (i < wire.length) {
      // `m:` is the message, spaces and colons included (section 4). It is
      // followed by nothing but the signature and then `via:`, the one
      // field nobody signs, which every relay appends to: `... m:<text>
      // sig:<sig> via:<calls>`. Those two are read off the end; the rest is
      // the message. A packet from before this order (`sig:` and `via:`
      // ahead of `m:`) reads as it always did.
      if (wire.startsWith('m:', i)) {
        final (text, tail) = _trailer(wire.substring(i + 2));
        out.add(MapEntry('m', text));
        out.addAll(tail);
        break;
      }

      var end = wire.indexOf(' ', i);
      if (end < 0) end = wire.length;
      final token = wire.substring(i, end);
      i = end + 1;

      final colon = token.indexOf(':');
      if (colon <= 0) continue; // not a field; skip it and keep reading
      final key = token.substring(0, colon);
      if (!_key.hasMatch(key)) continue;
      out.add(MapEntry(key, token.substring(colon + 1)));
    }

    if (out.isEmpty || out.first.key != 't') return null;
    return XprsPacket(out);
  }

  /// The fields that follow `m:` (section 4): `sig:` then `via:`, read from
  /// the end of [rest], each only in its own shape (no space; `via:` a
  /// comma list of callsigns), so a message that merely mentions them is
  /// left whole. (message, trailing fields in wire order)
  static (String, List<MapEntry<String, String>>) _trailer(String rest) {
    var text = rest;
    MapEntry<String, String>? via, sig;
    final v = _viaTail.firstMatch(text);
    if (v != null) {
      via = MapEntry('via', v.group(1)!);
      text = text.substring(0, v.start);
    }
    final g = _sigTail.firstMatch(text);
    if (g != null) {
      sig = MapEntry('sig', g.group(1)!);
      text = text.substring(0, g.start);
    }
    return (text, [?sig, ?via]);
  }

  static final RegExp _viaTail = RegExp(r' via:([A-Za-z0-9/-]+(?:,[A-Za-z0-9/-]+)*)$');
  static final RegExp _sigTail = RegExp(r' sig:(\S{40,})$');

  /// Fields that come after `m:`, in this order (section 4).
  static const List<String> trailing = ['sig', 'via'];

  /// The value of [key], or null. The first wins where a key repeats.
  String? operator [](String key) {
    for (final f in fields) {
      if (f.key == key) return f.value;
    }
    return null;
  }

  bool has(String key) => this[key] != null;

  /// The packet type, always the first field (design rule 2).
  String get type => fields.first.value;

  /// Rebuild the wire text, in the order section 4 sets: every field but
  /// `m:`, `sig:` and `via:` as it stands, then the message, then the
  /// signature, then `via:` (the only part a relay may change, at the very
  /// end). Round-trips `parse(x).encode() == x` for any packet in that
  /// order that this parser accepted without skipping a field; a packet in
  /// the old order (`sig:`/`via:` ahead of `m:`) comes out in the new one,
  /// with the same identifier and the same signature, which cover neither.
  String encode() {
    final head = <String>[];
    final tail = <String>[];
    String? m;
    for (final f in fields) {
      if (f.key == 'm') {
        m ??= 'm:${f.value}';
      } else if (trailing.contains(f.key)) {
        tail.add('${f.key}:${f.value}');
      } else {
        head.add('${f.key}:${f.value}');
      }
    }
    // sig: before via:, whatever order they were added in.
    tail.sort((a, b) => trailing
        .indexOf(a.substring(0, a.indexOf(':')))
        .compareTo(trailing.indexOf(b.substring(0, b.indexOf(':')))));
    return [...head, ?m, ...tail].join(' ');
  }

  /// This packet with [keys] removed, order otherwise untouched.
  ///
  /// Used to derive an identifier (`sig:` and `via:` come out first) and to
  /// build the bytes a signature covers.
  XprsPacket without(Set<String> keys) =>
      XprsPacket(fields.where((f) => !keys.contains(f.key)).toList());

  /// This packet with [key] set to [value], replacing the first occurrence or
  /// adding it when the key is new. Where it lands on the wire is
  /// [encode]'s business: `sig:` and `via:` after the message, every other
  /// field before it.
  XprsPacket with_(String key, String value) {
    final out = <MapEntry<String, String>>[];
    var replaced = false;
    for (final f in fields) {
      if (f.key == key && !replaced) {
        out.add(MapEntry(key, value));
        replaced = true;
      } else {
        out.add(f);
      }
    }
    if (!replaced) {
      final at = out.indexWhere((f) => f.key == 'm');
      out.insert(at < 0 ? out.length : at, MapEntry(key, value));
    }
    return XprsPacket(out);
  }

  /// How many bytes this packet occupies on the wire.
  ///
  /// UTF-8, not characters: the `text` value type is "any bytes, spaces
  /// included" (section 4.3), so a message with accents costs more than it
  /// looks and the 250-byte limit is about bytes.
  int get byteLength => utf8.encode(encode()).length;

  /// Whether it fits the limit every bearer has to honour.
  bool get fits => byteLength <= maxBytes;

  @override
  String toString() => encode();
}
