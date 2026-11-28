<#
.SYNOPSIS
    Generates receiver/obs/sbs-latency-probe-scene.json - an importable OBS 32.2.2
    scene collection that puts both halves of a tools/latency-probe Mode A
    measurement in ONE scene, 1:1, on a 1920x1080 canvas.

.DESCRIPTION
    The scene shows the same pattern twice: once as the live local Spout sender
    (the reference), once through the whole streaming round trip in a VDO.Ninja
    browser source carrying the SBS Alpha Unpack filter (the received).  The probe
    captures the composite through the virtual camera and decodes both instants
    from a single frame, so everything downstream of the composite cancels and no
    clock sync is needed (tools/latency-probe/README.md, "Mode A").

    Provenance.  No field name and no value shape is guessed.  Every structural
    block is copied VERBATIM, by object reference, from an artefact OBS 32.2.2
    itself wrote.  Where a numeric value had to be recomputed for this scene's
    geometry, the key set, the key ORDER and the number shape are still the
    artefact's; only the number changes, and every one is listed below.

    artefact 1 (scene skeleton, hotkeys, audio devices, browser source, shader
    filter, cropped scene-item transform, collection tail):

        receiver/obs/sbs-alpha-unpack-test.json   (opened READ-ONLY; committed,
        written by OBS 32.2.2 on this machine)

        * scene source "SBS ALPHA TEST"      -> scene skeleton + notes shape +
                                                id_counter shape
        * source       "VDO.Ninja PACKED (alpha unpacked)"
                                             -> browser_source skeleton (url /
                                                width 3840 / height 1080) and
                                                the scene item crop shape
        * filter       "SBS Alpha Unpack" on that source
                                             -> the shader_filter block for this
                                                exact .shader file, including the
                                                plugin's own setting keys
        * scene item for that source         -> the cropped scene-item transform
                                                (key set and key order)
        * source       "VDO.Ninja NORMAL (no shader)"
                                             -> NOT used: this scene needs no
                                                unfiltered second browser source
        * scene hotkeys, DesktopAudioDevice1/2, AuxAudioDevice1/2,
          quick_transitions, modules, virtual-camera, preview_locked,
          scaling_*, version -> copied verbatim

    artefact 2 (the Spout source - the only real spout_capture block available):

        %APPDATA%\obs-studio\basic\scenes\Untitled.json   (opened READ-ONLY)

        * source "Spout2 Capture"  (id spout_capture) -> the whole source block,
          every settings key.  spoutsenders is substituted; nothing else is.
        * source "Spout2 Capture 2" (id spout_capture, sender "Warudo") -> NOT
          used, but read: it is the only place on this machine that shows the
          optional "tickspeedlimit" key.  See DELIBERATE OMISSION below.

    artefact 3 (not a settings source - the authority for what the two numbers
    in crop_right / crop_bottom have to be):

        tools/latency-probe/latency_probe/protocol.py: BLOCK_W = 960,
        BLOCK_H = 540, and publish_canvas() writes that block at x = 0..959 of
        the base frame's colour (left) half, y = 0..539, alpha 255, on a
        1920x1080 base frame, and RAISES if the block would straddle the half
        boundary.  CANVAS_W = 1920, CANVAS_H = 1080.
        tools/latency-probe/latency_probe/cli.py:205-216: `--canvas 1920x1080`
        makes SpoutSink publish a 1920x1080 frame (the base frame, not the
        packed wire frame).  With no --canvas it publishes 960x540 and these
        crops would be wrong - hence the README's "expects to be running".

    Deliberately SUBSTITUTED, because copying the artefact's value would dangle
    on a target machine, would import somebody else's routing, or would be the
    wrong geometry for this measurement:

        * collection / scene / source / filter names and all uuids
        * the Spout sender name: "VTubeStudioSpout"  -> "latency-probe"
        * crop_right / crop_bottom on BOTH scene items: the artefact crops a
          3840x1080 packed source to its whole 1920x1080 left half (crop_right
          1920, crop_bottom 0); this scene crops each source to the 960x540
          pattern block only
        * the browser source's frame rate: the artefact sets none, so OBS's
          default (30) would apply while the sender publishes at 60.  The
          received half is re-composited at the browser source's rate, so a 30 Hz
          source leaves the received instant up to one browser frame stale and
          inflates the measured delta by up to ~33 ms (mean ~17 ms).  fps 60 with
          fps_custom true is a deliberate substitution: the frame rate belongs to
          the instrument, not to the display, and it has to be recorded with any
          figure quoted from a run.
        * shutdown on the browser source: set true, and this one is behavioural
          rather than cosmetic.  Left unchecked, the browser source registers as a
          peer to any Game Capture instance still using the same room / stream /
          password - "ghost peers" that the sender counts in its own diagnostics
          and fans out to, polluting readings taken from the sender and burning
          the receiver's resources for nothing.  The artefact sets no shutdown key
          at all, so an imported copy would rest on OBS's default.
        * pos / pos_rel on both items: the artefact's item sits at pos.x 2.5 and
          its pos_rel is stale (see STALE VALUE CAUGHT below); this scene needs
          (0,0) and (960,0)
        * the artefact's item scale 1.3333333730697632 -> 1.0.  1.3333 was the
          artefact's canvas fit (3840x1080 cropped to 1920x1080, scaled onto a
          2560x1440 canvas); any scale here would resize a 30x30 px cell grid
          and the probe rejects a scaled block by design
        * scale_ref 2560x1440 -> 1920x1080 (this canvas) and scale_rel
          accordingly
        * collection "resolution" 2560x1440 -> 1920x1080
        * scene name in scene_order / current_scene / current_program_scene
        * scene item "id": 1 and 2 (the artefact's two-item shape), "visible":
          TRUE on both - both halves must be in the composite at once, which is
          the whole point of the scene.  The artefact shows one and hides the
          other; this one shows both.
        * item "blend_type" / "blend_method" / "scale_filter": kept verbatim as
          "normal" / "default" / "disable" (the artefact's own values)
        * modules."auto-scene-switcher" -> inactive, with no scene or
          window_title references (the artefact points at nothing in particular
          but the key is global OBS state, not this scene's business)
        * transitions -> [] and current_transition -> "Fade" (a built-in,
          always registered), as the artefact already does

    DELIBERATE OMISSION, stated rather than guessed: this source has NO
    "tickspeedlimit" key.  The named block "Spout2 Capture" does not have one,
    and the brief says to copy that block's settings verbatim.  The neighbouring
    "Spout2 Capture 2" carries "tickspeedlimit": 1.  Reading the plugin source
    (untracked/dev-resources/obs-spout2-plugin/source/win-spout-source.cpp:22,77,238,
    412-418) shows tickspeedlimit is the *poll interval for finding a sender
    that is not there yet* - 1/"crazy", 100/"fast" (the plugin's own default),
    500/"normal", 1000/"slow" - and is not on the per-frame path.  Absent means
    the plugin default 100.  If a probe run starts OBS before the Python sender,
    adding "tickspeedlimit": 1 shortens how long the source stays blank.

    STALE VALUE CAUGHT IN ARTEFACT 1, and not copied.  OBS's own arithmetic for
    a scene item's relative transform, fitted against all 131 scene items in the
    three *.json collections in %APPDATA%\obs-studio\basic\scenes\ with zero
    mismatches, is:

        pos_rel    = (pos - canvas/2) / (canvasH/2)
        scale_rel  = scale * scale_ref / canvas
        bounds_rel = bounds / (canvasH/2)

    (both pos_rel components divide by canvasH/2 - 720 on a 2560x1440 canvas -
    which is why a top-left item is (-1.7777777910232544, -1.0) = (-cx/cy, -1)).
    The committed artefact's cropped item carries pos.x 2.5 with pos_rel.x
    -1.7740740776062012; the formula gives -1.7743055556.  -1.7740740776062012
    is exactly what pos.x 2.6666667 gives, so that field is stale relative to
    its own pos.  The values written here are computed from this scene's own
    pos and canvas, not carried over.

    Reads the references only; never writes to them.  Writes exactly one file,
    inside receiver/obs/.

.PARAMETER ReferenceCollection
    The artefact the schema blocks are copied from.  Defaults to the committed
    receiver/obs/sbs-alpha-unpack-test.json.  Opened read-only.

.PARAMETER SpoutReferenceCollection
    The collection holding the real spout_capture source block.  Defaults to
    this machine's live "Untitled" collection.  Opened read-only.

.PARAMETER OutFile
    Output path.  Defaults to sbs-latency-probe-scene.json next to this script.

.EXAMPLE
    pwsh -File receiver/obs/make-latency-probe-scene.ps1
#>
[CmdletBinding()]
param(
    [string]$ReferenceCollection = (Join-Path $PSScriptRoot 'sbs-alpha-unpack-test.json'),
    [string]$SpoutReferenceCollection = (Join-Path $env:APPDATA 'obs-studio\basic\scenes\Untitled.json'),
    [string]$OutFile = (Join-Path $PSScriptRoot 'sbs-latency-probe-scene.json')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# --- Constants taken from the artefacts and this machine's OBS install ---

$PrevVer        = 537001986            # OBS 32.2.2's own prev_ver stamp, as in artefact 1
$MainCanvasUuid = '6c69626f-6273-4c00-9d88-c5136d61696e'   # artefact 1's canvas_uuid

$CanvasW        = 1920                 # protocol.CANVAS_W / CANVAS_H: keeps the packed
$CanvasH        = 1080                 # wire frame at 3840x1080
$BlockW         = 960                  # protocol.BLOCK_W
$BlockH         = 540                  # protocol.BLOCK_H

$BaseW          = 1920                 # the frame SpoutSink publishes with --canvas 1920x1080
$BaseH          = 1080
$PackedW        = 3840                 # 2 x base width: the SBS packed wire frame, and the
$PackedH        = 1080                 # browser source's own size in artefact 1

$RefPosX        = 0                    # canvas position of the reference item
$RefPosY        = 0
$RecvPosX       = $BlockW              # 960: the received item sits beside it
$RecvPosY       = 0

$CollectionName = 'sbs-latency-probe-scene'
$SceneName      = 'SBS LATENCY PROBE'
$RefSrcName     = 'latency-probe sender (Spout, reference)'
$RecvSrcName    = 'VDO.Ninja received (SBS alpha unpacked)'
$FilterName     = 'SBS Alpha Unpack'
$SenderName     = 'latency-probe'      # == sender.SENDER_DEFAULT / README "Run it"
$SpoutSrcName   = 'Spout2 Capture'     # the artefact source whose block is copied

# Absolute path to the shader, as artefact 1 stores it: absolute, forward-slashed.
$ShaderFileName = 'D:/Projects/quick-heisenberg/Pilot-Gamecapture/receiver/sbs-alpha-unpack.shader'

# --- Load the references (read-only) ---

foreach ($ref in @($ReferenceCollection, $SpoutReferenceCollection)) {
    if (-not (Test-Path -LiteralPath $ref -PathType Leaf)) {
        throw "Reference collection not found: $ref"
    }
}
$tpl   = Get-Content -Raw -LiteralPath $ReferenceCollection      | ConvertFrom-Json
$spout = Get-Content -Raw -LiteralPath $SpoutReferenceCollection | ConvertFrom-Json

function Copy-Deep {
    param($InputObject)
    if ($null -eq $InputObject) { return $null }
    if ($InputObject -is [System.Management.Automation.PSCustomObject]) {
        $ordered = [ordered]@{}
        foreach ($p in $InputObject.PSObject.Properties) {
            $ordered[$p.Name] = Copy-Deep $p.Value
        }
        return [pscustomobject]$ordered
    }
    if ($InputObject -is [System.Collections.IEnumerable] -and $InputObject -isnot [string]) {
        # Build into a List and return it with the unary comma so PowerShell does not
        # unroll it. Unrolling is what turns an empty array into $null, which would
        # turn a reference "hotkeys": {} shape into null.
        $list = [System.Collections.Generic.List[object]]::new()
        foreach ($i in $InputObject) { $list.Add((Copy-Deep $i)) }
        return , $list.ToArray()
    }
    return $InputObject
}

# --- Pick the artefact blocks out of artefact 1 ---

function Get-TemplateSource {
    param([Parameter(Mandatory)][string]$Name)
    $s = @($tpl.sources | Where-Object { $_.name -eq $Name })
    if ($s.Count -ne 1) { throw "Expected exactly one source named '$Name' in $ReferenceCollection, found $($s.Count)." }
    return $s[0]
}

$sceneTpl  = @($tpl.sources | Where-Object { $_.id -eq 'scene' })
if ($sceneTpl.Count -ne 1) { throw "Expected exactly one scene source in $ReferenceCollection, found $($sceneTpl.Count)." }
$sceneTpl  = $sceneTpl[0]

$browserTpl = Get-TemplateSource 'VDO.Ninja PACKED (alpha unpacked)'
if ($browserTpl.id -ne 'browser_source') {
    throw "Template source 'VDO.Ninja PACKED (alpha unpacked)' has id '$($browserTpl.id)', expected 'browser_source'."
}

$filterTpl = @($browserTpl.filters | Where-Object { $_.id -eq 'shader_filter' })
if ($filterTpl.Count -ne 1) {
    throw "Template browser source should carry exactly one shader_filter; found $($filterTpl.Count)."
}
$filterTpl = $filterTpl[0]
if ($filterTpl.settings.shader_file_name -ne $ShaderFileName) {
    throw "Template shader_filter points at '$($filterTpl.settings.shader_file_name)', expected '$ShaderFileName'."
}
if ($filterTpl.settings.from_file -ne $true -or $filterTpl.settings.override_entire_effect -ne $false) {
    throw "Template shader_filter is not in 'load from file' mode (from_file=$($filterTpl.settings.from_file), override_entire_effect=$($filterTpl.settings.override_entire_effect))."
}

$itemTpl = @($sceneTpl.settings.items | Where-Object { $_.source_uuid -eq $browserTpl.uuid })
if ($itemTpl.Count -ne 1) { throw "Expected one scene item for the template browser source, found $($itemTpl.Count)." }
$itemTpl = $itemTpl[0]

# The browser source must already be the packed wire frame for a 1920x1080 base:
# a shader filter cannot change a source's dimensions, so a source sized to the
# base frame would put the pattern block in the wrong half of the shader's split.
if ($browserTpl.settings.width -ne $PackedW -or $browserTpl.settings.height -ne $PackedH) {
    throw ("Template browser source is $($browserTpl.settings.width)x$($browserTpl.settings.height); " +
           "this scene needs the $($PackedW)x$($PackedH) packed wire frame.")
}

$viewerUrl = $browserTpl.settings.url
if ($viewerUrl -notmatch '^https://vdo\.ninja/\?view=') {
    throw "Template browser source url '$viewerUrl' is not a VDO.Ninja viewer URL."
}

$globalAudioKeys = @('DesktopAudioDevice1', 'DesktopAudioDevice2', 'AuxAudioDevice1', 'AuxAudioDevice2')
foreach ($k in $globalAudioKeys) {
    if (-not ($tpl.PSObject.Properties.Name -contains $k)) {
        throw "Template collection is missing '$k'; refusing to guess its shape."
    }
}

# --- Pick the Spout source block out of artefact 2 ---

$spoutCandidates = @($spout.sources | Where-Object { $_.name -eq $SpoutSrcName -and $_.id -eq 'spout_capture' })
if ($spoutCandidates.Count -ne 1) {
    throw ("Expected exactly one source named '$SpoutSrcName' with id 'spout_capture' in " +
           "$SpoutReferenceCollection, found $($spoutCandidates.Count).")
}
$spoutTpl = $spoutCandidates[0]
if (-not ($spoutTpl.settings.PSObject.Properties.Name -contains 'spoutsenders')) {
    throw "Source '$SpoutSrcName' carries no 'spoutsenders' setting; refusing to guess the sender key."
}
if ($spoutTpl.PSObject.Properties.Name -contains 'filters') {
    # The named block has no filters and a source with no filters omits the key
    # entirely in artefact 1 (534 sources omit it; 0 write "filters": []).
    Write-Host "note: '$SpoutSrcName' now carries a filters key; dropping it (this scene adds no filters)."
}

# --- New uuids ---
# OBS writes plain lowercase hyphenated v4 uuids for every source, filter and item.
$uuidScene  = [guid]::NewGuid().ToString()
$uuidRef    = [guid]::NewGuid().ToString()
$uuidRecv   = [guid]::NewGuid().ToString()
$uuidFilter = [guid]::NewGuid().ToString()

# --- The shader filter: artefact 1's block verbatim, with this scene's identity ---
$filter = Copy-Deep $filterTpl
$filter.name = $FilterName
$filter.uuid = $uuidFilter

# --- The Spout source: artefact 2's block verbatim, sender name substituted ---
$refSource = Copy-Deep $spoutTpl
$refSource.name = $RefSrcName
$refSource.uuid = $uuidRef
$refSource.settings.spoutsenders = $SenderName
$refSource.PSObject.Properties.Remove('filters')     # no-op when absent: nothing to add

# --- The browser source: artefact 1's block verbatim, url/size unchanged ---
$recvSource = Copy-Deep $browserTpl
$recvSource.name = $RecvSrcName
$recvSource.uuid = $uuidRecv
$recvSource.settings = Copy-Deep $browserTpl.settings   # url, width 3840, height 1080
# The frame rate is part of the measuring instrument, not a display preference.
# The artefact sets no fps at all, so OBS's default (30) applies while the sender
# publishes at 60: the received half is only re-composited at the browser source's
# rate, which makes the received instant up to one browser frame stale and inflates
# the measured delta by up to ~33 ms (~17 ms on average).  Set it explicitly, in
# OBS's own key order (fps, then fps_custom).
$recvSource.settings = $recvSource.settings |
    Add-Member -NotePropertyName 'fps' -NotePropertyValue 60 -PassThru |
    Add-Member -NotePropertyName 'fps_custom' -NotePropertyValue $true -PassThru |
    # Shutdown when not visible is a behavioural requirement, not resource hygiene.
    # Left unchecked, the browser source registers as a peer to any Game Capture
    # instance still using the same room / stream / password: the sender then fans
    # out to "ghost peers" that its own diagnostics count, which pollutes any
    # reading taken from the sender, and it burns the receiver's resources for
    # nothing.  The artefact sets no shutdown key, so an imported copy would rest on
    # OBS's default for it; set it, and record it as a substitution.
    Add-Member -NotePropertyName 'shutdown' -NotePropertyValue $true -PassThru
$recvSource.filters = @($filter)

# --- Geometry, from the artefact's crop shape and this scene's numbers ---
#
# crop_left / crop_top are pixels cut from the left / top edge; crop_right /
# crop_bottom are pixels cut from the right / bottom edge.  Artefact 1 proves it:
# its item crops a 3840x1080 source with crop_right 1920 to leave the left half.
# The visible region is therefore [crop_left, srcW - crop_right) x
# [crop_top, srcH - crop_bottom), i.e.
#
#   reference: 1920x1080 Spout frame, block at (0,0)-(959,539)
#              crop 0 / 0 / (1920-960)=960 / (1080-540)=540  -> 960x540 at source (0,0)
#   received:  3840x1080 browser source, shader output, block at (0,0)-(959,539)
#              crop 0 / 0 / (3840-960)=2880 / (1080-540)=540 -> 960x540 at source (0,0)
#
# 1:1 means scale 1.0 with bounds_type 0 (no bounding box).  align 5 is
# OBS_ALIGN_LEFT|OBS_ALIGN_TOP, so pos is the visible region's top-left corner on
# the canvas.
$refCropRight   = $BaseW - $BlockW      # 960
$refCropBottom  = $BaseH - $BlockH      # 540
$recvCropRight  = $PackedW - $BlockW    # 2880
$recvCropBottom = $PackedH - $BlockH    # 540

# Relative transform, OBS's own arithmetic (see the header):
#   pos_rel = (pos - canvas/2) / (canvasH/2)
# Computed here in float32, which is what OBS stores and what makes the reference
# item's (-1.7777777910232544, -1.0) byte-identical to the real collections'.
function Get-PosRel {
    param([double]$X, [double]$Y)
    return [pscustomobject]([ordered]@{
        'x' = [double][single](($X - $CanvasW / 2.0) / ($CanvasH / 2.0))
        'y' = [double][single](($Y - $CanvasH / 2.0) / ($CanvasH / 2.0))
    })
}

function Get-ScaleRel {
    param([double]$ScaleX, [double]$ScaleY, [double]$RefW, [double]$RefH)
    return [pscustomobject]([ordered]@{
        'x' = [double][single]($ScaleX * $RefW / $CanvasW)
        'y' = [double][single]($ScaleY * $RefH / $CanvasH)
    })
}

function New-SceneItem {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$SourceUuid,
        [Parameter(Mandatory)][int]$Id,
        [Parameter(Mandatory)][double]$PosX,
        [Parameter(Mandatory)][double]$PosY,
        [Parameter(Mandatory)][int]$CropRight,
        [Parameter(Mandatory)][int]$CropBottom
    )
    $item = Copy-Deep $itemTpl
    $item.name        = $Name
    $item.source_uuid = $SourceUuid
    $item.id          = $Id
    $item.visible     = $true         # both halves in the composite: that is the scene
    $item.locked      = $false
    $item.rot         = 0.0

    # scale_ref == this canvas, so scale_rel == scale and the relative values mean
    # what they say on a 1920x1080 canvas.
    $item.scale_ref = [pscustomobject]([ordered]@{ 'x' = [double]$CanvasW; 'y' = [double]$CanvasH })
    $item.align     = 5               # OBS_ALIGN_LEFT | OBS_ALIGN_TOP: pos is the top-left corner
    $item.crop_left   = 0
    $item.crop_top    = 0
    $item.crop_right  = $CropRight
    $item.crop_bottom = $CropBottom

    $item.pos       = [pscustomobject]([ordered]@{ 'x' = [double]$PosX; 'y' = [double]$PosY })
    $item.pos_rel   = Get-PosRel -X $PosX -Y $PosY
    $item.scale     = [pscustomobject]([ordered]@{ 'x' = 1.0; 'y' = 1.0 })
    $item.scale_rel = Get-ScaleRel -ScaleX 1.0 -ScaleY 1.0 -RefW $CanvasW -RefH $CanvasH

    return $item
}

$refItem  = New-SceneItem -Name $RefSrcName  -SourceUuid $uuidRef  -Id 1 `
    -PosX $RefPosX  -PosY $RefPosY  -CropRight $refCropRight  -CropBottom $refCropBottom
$recvItem = New-SceneItem -Name $RecvSrcName -SourceUuid $uuidRecv -Id 2 `
    -PosX $RecvPosX -PosY $RecvPosY -CropRight $recvCropRight -CropBottom $recvCropBottom

# OBS's id_counter is the last id it handed out: artefact scenes have id_counter
# equal to their highest item id ("PACKED OUT" 12 with max id 12, "PACKED OUT vts
# test" 10 with max id 10), so the next item OBS adds gets 3 here and no id repeats.
$itemIds   = @($refItem.id, $recvItem.id)
$idCounter = [int]($itemIds | Measure-Object -Maximum).Maximum    # [int]: the artefact writes 2, not 2.0

# --- The scene ---
# One hide/show hotkey pair per item id, plus OBSBasic.SelectScene, exactly as the
# artefact scenes do.
$scene = Copy-Deep $sceneTpl
$scene.name = $SceneName
$scene.uuid = $uuidScene
$scene.settings = [pscustomobject]([ordered]@{
    'custom_size' = $sceneTpl.settings.custom_size
    'id_counter'  = $idCounter
    'items'       = @($refItem, $recvItem)
    'notes'       = $sceneTpl.settings.notes
})
$scene.hotkeys = [pscustomobject]([ordered]@{
    'libobs.hide_scene_item.1' = @()
    'libobs.hide_scene_item.2' = @()
    'libobs.show_scene_item.1' = @()
    'libobs.show_scene_item.2' = @()
    'OBSBasic.SelectScene'     = @()
})
$scene.canvas_uuid = $MainCanvasUuid

# --- The collection ---
$collection = [pscustomobject]([ordered]@{})
$collection | Add-Member -NotePropertyName 'name' -NotePropertyValue $CollectionName
foreach ($k in $globalAudioKeys) {
    $collection | Add-Member -NotePropertyName $k -NotePropertyValue (Copy-Deep $tpl.$k)
}
$collection | Add-Member -NotePropertyName 'sources'              -NotePropertyValue @($scene, $refSource, $recvSource)
$collection | Add-Member -NotePropertyName 'groups'               -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'scene_order'          -NotePropertyValue @([pscustomobject]([ordered]@{ 'name' = $SceneName }))
$collection | Add-Member -NotePropertyName 'current_scene'        -NotePropertyValue $SceneName
$collection | Add-Member -NotePropertyName 'current_program_scene' -NotePropertyValue $SceneName
$collection | Add-Member -NotePropertyName 'canvases'             -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'current_transition'   -NotePropertyValue 'Fade'
$collection | Add-Member -NotePropertyName 'transition_duration'  -NotePropertyValue 300
$collection | Add-Member -NotePropertyName 'transitions'          -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'quick_transitions'    -NotePropertyValue (Copy-Deep $tpl.quick_transitions)
$collection | Add-Member -NotePropertyName 'saved_projectors'     -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'preview_locked'       -NotePropertyValue $tpl.preview_locked
$collection | Add-Member -NotePropertyName 'scaling_enabled'      -NotePropertyValue $tpl.scaling_enabled
$collection | Add-Member -NotePropertyName 'scaling_level'        -NotePropertyValue $tpl.scaling_level
$collection | Add-Member -NotePropertyName 'scaling_off_x'        -NotePropertyValue $tpl.scaling_off_x
$collection | Add-Member -NotePropertyName 'scaling_off_y'        -NotePropertyValue $tpl.scaling_off_y
$collection | Add-Member -NotePropertyName 'virtual-camera'       -NotePropertyValue (Copy-Deep $tpl.'virtual-camera')

# modules: the artefact's module state minus anything that references a scene or a
# window that will not exist in this collection.
$modules = Copy-Deep $tpl.modules
$modules.'auto-scene-switcher' = [pscustomobject]([ordered]@{
    'interval'                 = $tpl.modules.'auto-scene-switcher'.interval
    'non_matching_scene'       = ''
    'switch_if_not_matching'   = $false
    'active'                   = $false
    'switches'                 = @()
})
$collection | Add-Member -NotePropertyName 'modules'    -NotePropertyValue $modules
$collection | Add-Member -NotePropertyName 'resolution' -NotePropertyValue ([pscustomobject]([ordered]@{ 'x' = $CanvasW; 'y' = $CanvasH }))
$collection | Add-Member -NotePropertyName 'version'    -NotePropertyValue $tpl.version

# --- Last look before writing ---
$uuids = @($scene.uuid, $refSource.uuid, $recvSource.uuid, $filter.uuid)
if (($uuids | Sort-Object -Unique).Count -ne $uuids.Count) {
    throw "Generated duplicate uuids: $($uuids -join ', ')"
}
$ids = @($scene.settings.items | ForEach-Object { $_.id })
if (($ids | Sort-Object -Unique).Count -ne $ids.Count) {
    throw "Generated duplicate scene item ids: $($ids -join ', ')"
}
foreach ($it in $scene.settings.items) {
    $src = @($collection.sources | Where-Object { $_.uuid -eq $it.source_uuid })
    if ($src.Count -ne 1) { throw "Scene item '$($it.name)' points at $($src.Count) sources." }
    # A Spout source has no width setting: its size is the sender's, and the only
    # thing this script knows about it is the --canvas contract in the README.
    # (StrictMode forbids reading a property that is not there, hence the check.)
    $visW = if ($src[0].settings.PSObject.Properties.Name -contains 'width') { $src[0].settings.width } else { $BaseW }
    if ($visW - $it.crop_right - $it.crop_left -ne $BlockW) {
        throw "Scene item '$($it.name)': $visW - crop_right $($it.crop_right) - crop_left $($it.crop_left) is not the $BlockW px block width."
    }
}

# --- Write ---
$outDir = Split-Path -Parent $OutFile
if (-not (Test-Path -LiteralPath $outDir -PathType Container)) {
    throw "Output directory does not exist: $outDir"
}
# Guard: refuse to write anywhere near the live OBS configuration.
$obsScenes = Join-Path $env:APPDATA 'obs-studio'
if ($OutFile.StartsWith($obsScenes, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to write into the live OBS configuration: $OutFile"
}

$json = $collection | ConvertTo-Json -Depth 100
Set-Content -LiteralPath $OutFile -Value $json -Encoding utf8NoBOM

Write-Host "Wrote $OutFile"
Write-Host ("  schema     : {0}" -f $ReferenceCollection)
Write-Host ("  spout block: {0}  (source '{1}', settings {2})" -f $SpoutReferenceCollection, $SpoutSrcName, (($spoutTpl.settings.PSObject.Properties.Name) -join ', '))
Write-Host ("  canvas     : {0}x{1}" -f $CanvasW, $CanvasH)
Write-Host ("  sources    : {0}" -f (($collection.sources | ForEach-Object { "$($_.name) [$($_.id)]" }) -join ' | '))
foreach ($it in $scene.settings.items) {
    $src = @($collection.sources | Where-Object { $_.uuid -eq $it.source_uuid })[0]
    $hasSize = $src.settings.PSObject.Properties.Name -contains 'width'
    $visW = if ($hasSize) { $src.settings.width } else { $BaseW }
    $visH = if ($hasSize) { $src.settings.height } else { $BaseH }
    $w = $visW - $it.crop_left - $it.crop_right
    $h = $visH - $it.crop_top - $it.crop_bottom
    Write-Host ("  item id={0}: '{1}'  source {2}x{3}  crop {4}/{5}/{6}/{7}  -> {8}x{9} at scale {10}  canvas ({11},{12})-({13},{14})" -f `
        $it.id, $it.name, $visW, $visH, $it.crop_left, $it.crop_top, $it.crop_right, $it.crop_bottom, `
        $w, $h, $it.scale.x, $it.pos.x, $it.pos.y, ($it.pos.x + $w - 1), ($it.pos.y + $h - 1))
}
