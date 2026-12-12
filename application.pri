HEADERS += $$PWD/src/core/renderhash.h
# The application sources and settings.
QT += core gui gui-private network qml quick quickcontrols2
unix:!macx: QT += dbus
unix:!macx: DEFINES += OMAVECTOR_HAS_DBUS
CONFIG += c++20
INCLUDEPATH += $$PWD/src
HEADERS += $$PWD/src/importtask.h $$PWD/src/core/readbudget.h $$PWD/src/core/pngimage.h
SOURCES += $$PWD/src/fileactions.cpp $$PWD/src/importtask.cpp $$PWD/src/importjobs.cpp $$PWD/src/core/readbudget.cpp $$PWD/src/core/pngimage.cpp
HEADERS += $$PWD/src/core/artworkimport.h
HEADERS += $$PWD/src/core/paragraphstyle.h
SOURCES += $$PWD/src/core/paragraphstyle.cpp
HEADERS += $$PWD/src/core/characterstyle.h $$PWD/src/core/characterbridge.h
SOURCES += $$PWD/src/core/characterstyle.cpp $$PWD/src/core/characterbridge.cpp
SOURCES += $$PWD/src/core/artworkimport.cpp $$PWD/src/core/importverify.cpp $$PWD/src/core/pdfblend.cpp
SOURCES += $$PWD/src/core/pdfcalibrated.cpp
HEADERS += $$PWD/src/core/pdfdevicen.h
SOURCES += $$PWD/src/core/pdfdevicen.cpp
HEADERS += $$PWD/src/core/pdfcalibrated.h
HEADERS += $$PWD/src/core/pdfblend.h $$PWD/src/core/pdfimagecodec.h $$PWD/src/core/pdfmaskform.h
SOURCES += $$PWD/src/core/pdfimagecodec.cpp $$PWD/src/core/pdffont.cpp
HEADERS += $$PWD/src/core/pdffont.h
SOURCES += $$PWD/src/core/embeddedfont.cpp
HEADERS += $$PWD/src/core/embeddedfont.h
CONFIG += link_pkgconfig
PKGCONFIG += poppler-glib freetype2 icu-uc librsvg-2.0
HEADERS += $$PWD/src/core/svgfilters.h
SOURCES += $$PWD/src/core/svgfilters.cpp

# The canvas display shader uses Qt's own RHI device. CPU-only builds retain
# all features and do not need private RHI headers or Vulkan development files.
NO_CANVAS_GPU = $$(NO_CANVAS_GPU)
isEmpty(NO_CANVAS_GPU) {
    QT += gui-private
    DEFINES += HAVE_CANVAS_GPU
    RESOURCES += $$PWD/src/shaders/canvas.qrc
}
SOURCES += $$PWD/src/core/skiagpusurface.cpp $$PWD/src/canvasgpu.cpp $$PWD/src/canvassurface.cpp $$PWD/src/gpuselection.cpp
HEADERS += $$PWD/src/core/skiagpusurface.h $$PWD/src/canvasgpu.h $$PWD/src/canvassurface.h $$PWD/src/gpuselection.h
SOURCES += $$PWD/src/canvasscene.cpp
HEADERS += $$PWD/src/canvasscene.h


HEADERS += \
    $$PWD/src/nativeoperations.h $$PWD/src/exporttask.h $$PWD/src/numericvalue.h \
    $$PWD/src/core/pathdata.h \
    $$PWD/src/core/node.h \
    $$PWD/src/core/document.h $$PWD/src/core/undostack.h \
    $$PWD/src/core/svgio.h \
    $$PWD/src/core/commands.h \
    $$PWD/src/core/geometry.h \
    $$PWD/src/core/livepaint.h \
    $$PWD/src/core/liveobjects.h \
    $$PWD/src/core/mesh.h $$PWD/src/core/pdfmesh.h \
    $$PWD/src/core/freeform.h \
    $$PWD/src/core/puppet.h $$PWD/src/core/puppetscene.h $$PWD/src/core/perspective.h $$PWD/src/core/printpdf.h $$PWD/src/core/solid3d.h \
    $$PWD/src/core/painter.h $$PWD/src/core/skiapainter.h $$PWD/src/core/skiapath.h $$PWD/src/core/brushes.h \
    $$PWD/src/core/renderer.h $$PWD/src/core/textlayout.h $$PWD/src/core/hyphenation.h $$PWD/src/core/effects.h $$PWD/src/core/tracer.h $$PWD/src/core/colorproof.h $$PWD/src/core/printcolor.h $$PWD/src/core/devicecmyk.h $$PWD/src/core/vectorimport.h $$PWD/src/core/importreport.h $$PWD/src/core/pdfimport.h $$PWD/src/core/psimport.h $$PWD/src/core/dxf.h $$PWD/src/core/zipfile.h $$PWD/src/core/rasterlayers.h \
    $$PWD/src/core/exporter.h \
    $$PWD/src/windowmanager.h $$PWD/src/backend.h $$PWD/src/portalfiledialog.h \
    $$PWD/src/snapping.h \
    $$PWD/src/objectmodel.h \
    $$PWD/src/historymodel.h \
    $$PWD/src/canvasitem.h $$PWD/src/overlaypainter.h $$PWD/src/scripting.h $$PWD/src/scriptlibrary.h $$PWD/src/commandregistry.h $$PWD/src/macrorecorder.h

SOURCES += \
    $$PWD/src/nativeoperations.cpp $$PWD/src/nativejobs.cpp $$PWD/src/exporttask.cpp $$PWD/src/exportmanagement.cpp $$PWD/src/numericvalue.cpp \
    $$PWD/src/core/pathdata.cpp \
    $$PWD/src/core/node.cpp \
    $$PWD/src/core/document.cpp \
    $$PWD/src/core/svgio.cpp \
    $$PWD/src/core/commands.cpp \
    $$PWD/src/core/geometry.cpp \
    $$PWD/src/core/livepaint.cpp \
    $$PWD/src/core/liveobjects.cpp \
    $$PWD/src/livepaintgroups.cpp \
    $$PWD/src/core/mesh.cpp $$PWD/src/core/pdfmesh.cpp \
    $$PWD/src/core/freeform.cpp $$PWD/src/freeformgradient.cpp \
    $$PWD/src/canvasfreeform.cpp \
    $$PWD/src/core/puppet.cpp $$PWD/src/core/puppetscene.cpp $$PWD/src/puppetwarp.cpp $$PWD/src/canvaspuppet.cpp \
    $$PWD/src/core/perspective.cpp $$PWD/src/perspectivegrid.cpp $$PWD/src/canvasperspective.cpp \
    $$PWD/src/core/printpaint.cpp $$PWD/src/core/printpdf.cpp $$PWD/src/printsettings.cpp \
    $$PWD/src/core/solid3d.cpp $$PWD/src/solid3dobject.cpp \
    $$PWD/src/core/painter.cpp $$PWD/src/core/skiapainter.cpp $$PWD/src/core/skiapath.cpp $$PWD/src/core/brushes.cpp \
    $$PWD/src/core/renderer.cpp $$PWD/src/core/textlayout.cpp $$PWD/src/core/hyphenation.cpp $$PWD/src/core/effects.cpp $$PWD/src/core/tracer.cpp $$PWD/src/core/colorproof.cpp $$PWD/src/core/printcolor.cpp $$PWD/src/core/devicecmyk.cpp $$PWD/src/core/vectorimport.cpp $$PWD/src/core/pdfimport.cpp $$PWD/src/core/psimport.cpp $$PWD/src/core/dxf.cpp $$PWD/src/core/zipfile.cpp $$PWD/src/core/rasterlayers.cpp \
    $$PWD/src/core/exporter.cpp $$PWD/src/core/eps.cpp \
    $$PWD/src/windowmanager.cpp $$PWD/src/portalfiledialog.cpp $$PWD/src/documentpackage.cpp $$PWD/src/documentsessions.cpp $$PWD/src/sessionrestore.cpp $$PWD/src/externalfiles.cpp \
    $$PWD/src/backend.cpp $$PWD/src/artboardmanagement.cpp $$PWD/src/unitmanagement.cpp $$PWD/src/tabmanagement.cpp $$PWD/src/fontmanagement.cpp $$PWD/src/recolorartwork.cpp \
    $$PWD/src/snapping.cpp \
    $$PWD/src/objectmodel.cpp \
    $$PWD/src/historymodel.cpp \
    $$PWD/src/canvasitem.cpp $$PWD/src/canvastools.cpp $$PWD/src/livefeatures.cpp $$PWD/src/workflowfeatures.cpp $$PWD/src/arrangefeatures.cpp $$PWD/src/drawingfeatures.cpp $$PWD/src/overlaypainter.cpp $$PWD/src/scripting.cpp $$PWD/src/scriptlibrary.cpp $$PWD/src/commandregistry.cpp $$PWD/src/macrorecorder.cpp

RESOURCES += $$PWD/src/resources.qrc

HEADERS += $$PWD/src/core/aiprivate.h $$PWD/src/core/psrecords.h
SOURCES += $$PWD/src/core/aiprivate.cpp
HEADERS += $$PWD/src/core/atecodec.h $$PWD/src/core/aitext.h
SOURCES += $$PWD/src/core/atecodec.cpp $$PWD/src/core/aitext.cpp
RESOURCES += $$PWD/assets/illustrator-text/text.qrc
LIBS += -lz -lzstd -lhyphen -lqpdf -lpng
unix:!macx: LIBS += -lfontconfig
include($$PWD/skia.pri)

include($$PWD/color.pri)

SOURCES += $$PWD/src/uigraphics.cpp $$PWD/src/quickbackend.cpp $$PWD/src/desktoptheme.cpp
HEADERS += $$PWD/src/uigraphics.h $$PWD/src/quickbackend.h $$PWD/src/desktoptheme.h

SOURCES += $$PWD/src/core/documentsnapshot.cpp $$PWD/src/backgroundsave.cpp $$PWD/src/foregroundsave.cpp $$PWD/src/snapshotjob.cpp $$PWD/src/snapshots.cpp
HEADERS += $$PWD/src/core/documentsnapshot.h $$PWD/src/snapshotjob.h

HEADERS += $$PWD/src/core/renderaudit.h
SOURCES += $$PWD/src/diagnostics.cpp
SOURCES += $$PWD/src/core/placementimport.cpp
HEADERS += $$PWD/src/documentfonts.h

HEADERS += $$PWD/src/color/artworkcolors.h
SOURCES += $$PWD/src/color/artworkcolors.cpp

HEADERS += $$PWD/src/agentcli.h
SOURCES += $$PWD/src/agentcli.cpp $$PWD/src/agenttransport.cpp $$PWD/src/agentskill.cpp
