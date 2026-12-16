# Portable text and hierarchy tags

Keep the raster art as the fallback. Put each text run on its own image layer with a cel in the first frame. Keep its paper, shadow and decorations on separate layers. An importer can then replace exactly the ink when it has the referenced font. Untagged ink, missing fonts and incompatible fonts should keep their raster rendering. A layer name alone does not identify text.

## Tag an offline copy

Use Python 3.11 or newer. Start from a reconciled export of the document. The following manifest matches a centered two-line label in a 1280 × 720 document.

```json
{
  "Order ticket": {"id":"ticket","pivot":[724,147]},
  "Order ticket/Ticket shadow": {"id":"ticket-shadow","pivot":[725,152]},
  "Order ticket/Paper": {"id":"ticket-paper","pivot":[724,147]},
  "Order ticket/Thumbtack": {"id":"ticket-pin","pivot":[724,147]},
  "Order ticket/Order - Pepperoni Pizza": {
    "id":"ticket-label",
    "text":"PEPPERONI\nPIZZA",
    "font":"PixelOperator8",
    "fontSha256":"5cccb9ef6cf18977b6e5721d49a1a6e78dd6a6f1c4f69537470f7dc1dc829ffc",
    "license":"CC0-1.0",
    "size":8,
    "lineHeight":11,
    "color":"#352F44",
    "rect":[688,162,72,18],
    "margins":[0,0,0,0],
    "align":"center",
    "verticalAlign":"top",
    "pivot":[724,162],
    "antialias":false
  }
}
```

Save the manifest as `ticket.json` and run the following from the Besprited root.

```sh
python3 tools/tag_layers.py board.aseprite ticket.json tagged.aseprite \
  --font PixelOperator8=fonts/PixelOperator8.ttf
python3 -B tools/test_tag_layers.py
```

The output must be a new file. The utility copies existing chunks, updates only the selected layer user-data strings and adjusts chunk counts and byte lengths. It preserves cel pixels, frame data, slices, existing user-data color, extra properties and unrelated notes. It refuses to overwrite a selected layer's unrelated note. Use unique slash-separated paths. Duplicated paths and IDs fail. When a layer moves or is renamed, update its manifest path and retain its ID. Give each group and child its own stable ID, including each nested Slice group. Avoid sharing a single ID between a group and its contents.

This is an annotation step. It neither draws text nor derives words from pixels. When changing the source string, update its raster fallback too. The normal Insert Text command still produces raster content. Verify the replacement at the target pixel scale. For a left-aligned mixed-case label use `"text":"Pepperoni\nPizza"`, `"rect":[695,162,58,18]`, `"align":"left"` and `"pivot":[695,162]`.

## Data contract

The standard ASE layer User Data chunk immediately follows the Layer chunk. Its UTF-8 text is `besprited:node:v1` or `besprited:text:v1`, one LF byte and one JSON object. Use an escaped newline inside the JSON source string. The node fields are a unique stable ID and optional pivot. Text adds the fields shown above. Unknown fields in the manifest are rejected. Coordinates are absolute canvas pixels from the top left, positive down. Rectangles use x, y, width, height. Margins are left, top, right, bottom. Horizontal alignment is left, center or right. Vertical alignment is top, middle or bottom. Size is pixels per em and line height is the baseline increment in pixels. Color uses #RRGGBB. For a paper origin of (688,138), the absolute pivot (724,147) corresponds to the local slice pivot (36,9).

Supply the chosen TTF or OTF explicitly for each font ID. The utility computes SHA-256 and checks any pinned digest. Only the ID, digest and supplied license label travel in the file. It never searches the OS font list, embeds the font or copies it to another project. Choose a font licensed for the destination and carry its license with the separately supplied font asset. A digest verifies identity only. The utility checks the font signature but does not evaluate license terms or glyph coverage. Downstream renderers can impose smaller size ranges and fall back to the ink layer.

The shared document worker reopens every save and compares layer and cel user data, slice names, keyframes, bounds, centers, pivots, slice data and raster content. It rejects files with unsupported lossy imports. Test game changes on a private copy before adopting a new source.
