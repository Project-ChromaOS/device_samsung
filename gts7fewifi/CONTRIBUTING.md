# Contributing to the SM-T733 port

Keep board-specific scripts, checksums, overlays and tests in this directory.
Register the board in the generic build repository. Keep image conversion,
container support, kernel subsystems and firmware changes independently reviewable.
Test existing Piano workflows whenever a shared default changes.

## Inputs and attribution

Use the [build guide](SM-T733-62.md) to reproduce the tested source set.
Record exact Git revisions or release SHA-256 digests for public dependencies.
Keep small platform patches next to the code applying them. Never commit
a second Mesa tree, a Mu checkout, personal logs, generated images, original
device backups, private firmware or signing material.

* [Interface headers and third-party notices](third_party/README.md)
* [GNSS and sensor dependencies](tools/fetch-msm.sh)
* [ARC graphics archives](tools/build-arc32.sh)
* [Local firmware manifest](config/samsung-gts7fewifi-62.vendor.sha256)

Keep copyright headers and license files with redistributed sources. The
sensor build stages the Hexagon RPC source archive, patches and build scripts.
Update its input checksums when the recipe changes.

## Validation and release

Run `python3 -B -m unittest discover -s tests -v` in this directory.
Keep the source-only CI path separate from strict post-staging validation.
Test the pinned checkout in a new workspace and verify the compressed image
in KVM. Record the exact tested commits and hardware coverage. The kernel
requires human review and DCO certification by the contributor.

Publish component revisions before updating the lock. Pin the vendor
repository separately to select a release. Refresh the lock after a squash
merge and repeat verification before publishing the release.
