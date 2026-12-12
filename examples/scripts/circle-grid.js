// Make a reusable grid of circles. The whole run is one undo step.
var ids = []
for (var row = 0; row < 4; row++) {
    for (var col = 0; col < 6; col++) {
        ids.push(backend.addEllipse(40 + col * 40, 40 + row * 40, 24, 24))
        backend.fill = '#27C2FF'
        backend.strokeWidth = 0
    }
}
backend.selectIds(ids)
print('Created ' + ids.length + ' circles.')
