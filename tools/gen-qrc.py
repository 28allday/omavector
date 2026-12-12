#!/usr/bin/env python3
"""Write the qmldir for every QML module under src/qml/OmaVector and the
resources.qrc that bakes Main.qml and the modules into the binary.
Singletons are detected from `pragma Singleton`."""
import pathlib, re
root = pathlib.Path(__file__).resolve().parent.parent
qml = root / "src" / "qml" / "OmaVector"
lines = ['<RCC>', '    <qresource prefix="/">', '        <file alias="Main.qml">Main.qml</file>', '    </qresource>']
for mod in sorted(p for p in qml.iterdir() if p.is_dir()):
    files = sorted(f for f in mod.glob("*.qml"))
    qd = [f"module OmaVector.{mod.name}"]
    for f in files:
        if f.read_text().lstrip().startswith("pragma Singleton"):
            qd.append(f"singleton {f.stem} 1.0 {f.name}")
    for f in files:
        if not f.read_text().lstrip().startswith("pragma Singleton"):
            qd.append(f"{f.stem} 1.0 {f.name}")
    (mod / "qmldir").write_text("\n".join(qd) + "\n")
    lines.append(f'    <qresource prefix="/qml/OmaVector/{mod.name}">')
    for f in files:
        lines.append(f'        <file alias="{f.name}">qml/OmaVector/{mod.name}/{f.name}</file>')
    lines.append(f'        <file alias="qmldir">qml/OmaVector/{mod.name}/qmldir</file>')
    lines.append('    </qresource>')
lines.append('</RCC>')
(root / "src" / "resources.qrc").write_text("\n".join(lines) + "\n")
print("wrote resources.qrc")
