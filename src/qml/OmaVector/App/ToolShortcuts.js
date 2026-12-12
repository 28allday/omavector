.pragma library
// Illustrator Windows defaults for equivalent tools. Keep unsupported Adobe
// keys free (Shift+D drawing modes). Alt+Shift combinations are OmaVector extensions.
// This catalogue drives activation, toolbar hints and every tool guide page.
var bindings = [
    {
        "tool": "select",
        "sequence": "V"
    },
    {
        "tool": "node",
        "sequence": "A"
    },
    {
        "tool": "magicwand",
        "sequence": "Y"
    },
    {
        "tool": "lasso",
        "sequence": "Q"
    },
    {
        "tool": "pen",
        "sequence": "P"
    },
    {
        "tool": "curvature",
        "sequence": "Shift+~"
    },
    {
        "tool": "addanchor",
        "sequence": "+"
    },
    {
        "tool": "deleteanchor",
        "sequence": "-"
    },
    {
        "tool": "anchorconvert",
        "sequence": "Shift+C"
    },
    {
        "tool": "text",
        "sequence": "T"
    },
    {
        "tool": "touchtype",
        "sequence": "Shift+T"
    },
    {
        "tool": "line",
        "sequence": "\\"
    },
    {
        "tool": "rect",
        "sequence": "M"
    },
    {
        "tool": "ellipse",
        "sequence": "L"
    },
    {
        "tool": "brush",
        "sequence": "B"
    },
    {
        "tool": "pencil",
        "sequence": "N"
    },
    {
        "tool": "blob",
        "sequence": "Shift+B"
    },
    {
        "tool": "rotate",
        "sequence": "R"
    },
    {
        "tool": "reflect",
        "sequence": "O"
    },
    {
        "tool": "scale",
        "sequence": "S"
    },
    {
        "tool": "width",
        "sequence": "Shift+W"
    },
    {
        "tool": "freetransform",
        "sequence": "E"
    },
    {
        "tool": "shapebuilder",
        "sequence": "Shift+M"
    },
    {
        "tool": "perspective",
        "sequence": "Shift+P"
    },
    {
        "tool": "mesh",
        "sequence": "U"
    },
    {
        "tool": "gradient",
        "sequence": "G"
    },
    {
        "tool": "eyedropper",
        "sequence": "I"
    },
    {
        "tool": "livepaint",
        "sequence": "K"
    },
    {
        "tool": "eraser",
        "sequence": "Shift+E"
    },
    {
        "tool": "scissors",
        "sequence": "C"
    },
    {
        "tool": "hand",
        "sequence": "H"
    },
    {
        "tool": "zoom",
        "sequence": "Z"
    },
    {
        "tool": "artboard",
        "sequence": "Shift+O"
    },
    {
        "tool": "calligraphy",
        "sequence": "Alt+Shift+C"
    },
    {
        "tool": "smooth",
        "sequence": "Alt+Shift+S"
    },
    {
        "tool": "reshape",
        "sequence": "Alt+Shift+D"
    },
    {
        "tool": "knife",
        "sequence": "Alt+Shift+K"
    },
    {
        "tool": "measure",
        "sequence": "Alt+Shift+U"
    },
    {
        "tool": "shear",
        "sequence": "Alt+Shift+R"
    },
    {
        "tool": "envelope",
        "sequence": "Alt+Shift+E"
    },
    {
        "tool": "puppet",
        "sequence": "Alt+Shift+P"
    },
    {
        "tool": "liquify",
        "sequence": "Shift+R"
    },
    {
        "tool": "join",
        "sequence": "Alt+Shift+J"
    },
    {
        "tool": "shaper",
        "sequence": "Shift+N"
    },
    {
        "tool": "blend",
        "sequence": "W"
    },
    {
        "tool": "symbolspray",
        "sequence": "Shift+S"
    },
    {
        "tool": "slice",
        "sequence": "Shift+K"
    },
    {
        "tool": "livepaintselect",
        "sequence": "Shift+L"
    },
    {
        "tool": "perspectiveselect",
        "sequence": "Shift+V"
    },
    {
        "tool": "graph",
        "sequence": "J"
    }
]
function forTool(id) {
    const entry = bindings.find(b => b.tool === id)
    return entry ? entry.sequence : ""
}
