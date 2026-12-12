# How OmaVector writes SVG

Documents are SVG. OmaVector writes plain SVG 1.1 with presentation
attributes, a `viewBox` covering every artboard, `<title>` elements for
object names, and one `<metadata>` block:

```xml
<metadata>
  <omavector:document version="1">
    <omavector:artboard id="artboard1" name="Poster" x="0" y="0" width="1920" height="1080" background="#FFFFFF"/>
  </omavector:document>
</metadata>
```

Layers are top-level `<g>` elements marked `omavector:layer="true"`;
a sublayer is the same inside its layer (Inkscape's `inkscape:groupmode`
layers and sublayers are recognised, and a document with sublayers marks
every layer that way too so Inkscape shows the same tree). Symbols are `<symbol>` definitions in `<defs>`
with a `<title>` for the name, and instances are `<use href="#id">`. Any
other renderer ignores the metadata.

An object's base fill and stroke are ordinary attributes, so every SVG
viewer shows them. The rest of the appearance stack rides inside the
element in the same namespace:

```xml
<rect id="plate" fill="#F4A261" stroke="#FFFFFF" stroke-width="18" paint-order="stroke"
      filter="url(#omavector-fx-plate)">
  <omavector:appearance>
    <omavector:stroke stroke="#2A1E3F" stroke-width="4"/>
    <omavector:effect type="drop-shadow" dx="0" dy="14" blur="22" color="#2A1E3F" opacity="0.45"/>
  </omavector:appearance>
</rect>
```

Browsers ignore the `omavector:` elements but do follow the `filter`,
which OmaVector writes as a plain `<filter>` fallback for blur, drop
shadow and outer glow (and regenerates on every save). Graphic styles
are `<omavector:graphic-style>` elements in the metadata.
