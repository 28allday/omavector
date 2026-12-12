// Give the current selection a cyan outline.
if (!backend.selectedCount) throw new Error('Select some artwork first.')
backend.stroke = '#27C2FF'
backend.strokeWidth = 2
print('Outlined ' + backend.selectedCount + ' object(s). Undo restores their appearance.')
