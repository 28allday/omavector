# Puppet Warp

Puppet Warp is a live path effect. Its pin coordinates are local to the
object, so moving, rotating or scaling the object also moves its rig.
Source paths and simple text remain editable until appearance expansion.

The field uses the rigid moving least squares formulation in section 2.3
of [Schaefer, McPhail and Warren, Image Deformation Using Moving Least
Squares (2006)](https://people.engr.tamu.edu/schaefer/research/mls.pdf).
The implementation computes a weighted 2D rotation at each evaluated
point. Untouched pins interpolate their holding positions; one pin gives
a translation. Singular covariance falls back to a finite translation.

Changing a posed pin layout freezes the current field as a completed
stage, then starts an identity stage with the revised pins. This keeps
adding/removing pins from changing the picture. New pins recover their
source location with a bounded numerical inverse, so Reset Pose can
return every remaining pin to the original source. There are at most 32
active pins and 16 completed stages. Invalid, oversized or non-finite
parameter sets leave the source path unchanged.

Curves are subdivided adaptively before mapping, with a recursion and
subdivision budget. Completed paths are cached by source geometry and
the complete effect parameters in a bounded thread-local cache. Raster,
PDF and EPS rendering use the same path effect as the canvas.

SVG writes a posed ordinary path and a private `omavector:puppet-source`
payload containing the original node and its effect. Native loading
restores the original shape/text type, source geometry and pin stages;
other viewers display the posed path. Loading bounds payload size and
recursion, and keeps the portable fallback if the payload is invalid.
Pin coordinates use full numeric precision in native effect metadata.

Puppet Warp supports individual vector shapes, compound
paths and unformatted text. It does not provide a shared rig for a
multicolour group, per-pin rotation/depth, raster warping or a skeleton.
