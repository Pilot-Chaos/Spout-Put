<#
.SYNOPSIS
    Generates receiver/obs/sbs-alpha-unpack-test.json - an importable OBS 32.2.2
    scene collection for testing receiver/sbs-alpha-unpack.shader.

.DESCRIPTION
    Provenance, so no field name or value shape is guessed. Every structural block
    is copied VERBATIM, by object reference, from an artefact OBS 32.2.2 itself
    wrote on this machine:

        Reference: %APPDATA%\obs-studio\basic\scenes\Untitled.json   (opened READ-ONLY)

        * scene source "PACKED OUT"  -> scene source skeleton + notes + id_counter shape
        * source       "Browser 5"   -> browser_source skeleton (url/width/height keys)
        * filter       "BLOCKER" on Browser 5
                                     -> the shader_filter shape for this exact .shader
                                        file, including the plugin's own setting keys
        * scene item for Browser 5   -> the cropped, visible scene-item transform
        * source       "Browser 7"   -> the same VDO.Ninja viewer URL, unfiltered
        * scene item for Browser 7   -> the uncropped, hidden scene-item transform
        * DesktopAudioDevice1/2, AuxAudioDevice1/2 -> copied verbatim

    Values that are GLOBAL to OBS rather than specific to this machine were checked
    across all 15 real collections in the scenes folder and are constant:

        scene source "mixers"                = 0
        browser_source "mixers"              = 255
        scene source "canvas_uuid"           = 6c69626f-6273-4c00-9d88-c5136d61696e
        browser_source "hotkeys"             = libobs.mute, libobs.unmute,
                                               libobs.push-to-mute, libobs.push-to-talk,
                                               ObsBrowser.Refresh
        a source with no filters             -> the "filters" key is OMITTED entirely
                                                (534 sources omit it; 0 write "filters": [])
        scene sources always carry "notes" and an "OBSBasic.SelectScene" hotkey
        a scene's hotkeys carry one libobs.hide_scene_item.<id> /
        libobs.show_scene_item.<id> pair per item id

    Deliberately SUBSTITUTED, because copying the reference value would dangle on a
    target machine or would import somebody else's routing:

        * collection / scene / source / filter names and all uuids
        * modules."auto-scene-switcher" -> inactive, with no scene or window_title
          references (the reference points at "Scene 3" and a Discord window)
        * transitions -> [] and current_transition -> "Fade" (a built-in, always
          registered); the reference's custom transitions point at plugin example
          files and luma textures that need not exist elsewhere
        * shader filter uniforms -> the shader's own documented defaults

    Reads the reference only; never writes to it. Writes exactly one file, inside
    receiver/obs/.

.PARAMETER ReferenceCollection
    The OBS scene collection to model the schema on. Defaults to this machine's
    live "Untitled" collection. Opened read-only.

.PARAMETER OutFile
    Output path. Defaults to sbs-alpha-unpack-test.json next to this script.

.EXAMPLE
    pwsh -File receiver/obs/make-scene-collection.ps1
#>
[CmdletBinding()]
param(
    [string]$ReferenceCollection = (Join-Path $env:APPDATA 'obs-studio\basic\scenes\Untitled.json'),
    [string]$OutFile = (Join-Path $PSScriptRoot 'sbs-alpha-unpack-test.json')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# --- Constants taken from the reference artefact and this machine's OBS install ---

$PrevVer        = 537001986            # OBS 32.2.2's own prev_ver stamp
$MainCanvasUuid = '6c69626f-6273-4c00-9d88-c5136d61696e'
$CanvasW        = 2560                 # == the reference's resolution, so scale_ref and
$CanvasH        = 1440                 #    the copied item transforms stay consistent
$CollectionName = 'sbs-alpha-unpack-test'
$SceneName      = 'SBS ALPHA TEST'
$PackedSrcName  = 'VDO.Ninja PACKED (alpha unpacked)'
$PlainSrcName   = 'VDO.Ninja NORMAL (no shader)'
$FilterName     = 'SBS Alpha Unpack'

# Absolute path to the shader. The reference proves OBS stores this absolute and
# with forward slashes.
$ShaderFileName = 'D:/Projects/quick-heisenberg/Pilot-Gamecapture/receiver/sbs-alpha-unpack.shader'

# --- Load the reference (read-only) ---

if (-not (Test-Path -LiteralPath $ReferenceCollection -PathType Leaf)) {
    throw "Reference collection not found: $ReferenceCollection"
}
$ref = Get-Content -Raw -LiteralPath $ReferenceCollection | ConvertFrom-Json

function Get-ReferenceSource {
    param([Parameter(Mandatory)][string]$Name)
    $s = @($ref.sources | Where-Object { $_.name -eq $Name })
    if ($s.Count -ne 1) { throw "Expected exactly one source named '$Name' in $ReferenceCollection, found $($s.Count)." }
    return $s[0]
}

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
        # turn the reference's "libobs.mute": [] into "libobs.mute": null.
        $list = [System.Collections.Generic.List[object]]::new()
        foreach ($i in $InputObject) { $list.Add((Copy-Deep $i)) }
        return , $list.ToArray()
    }
    return $InputObject
}

$sceneRef  = Get-ReferenceSource 'PACKED OUT'
$packedRef = Get-ReferenceSource 'Browser 5'
$plainRef  = Get-ReferenceSource 'Browser 7'

$blockerRef = @($packedRef.filters | Where-Object { $_.id -eq 'shader_filter' })
if ($blockerRef.Count -ne 1) {
    throw "Reference source 'Browser 5' should carry exactly one shader_filter; found $($blockerRef.Count)."
}
$blockerRef = $blockerRef[0]
if ($blockerRef.settings.shader_file_name -ne $ShaderFileName) {
    throw "Reference shader_filter points at '$($blockerRef.settings.shader_file_name)', expected '$ShaderFileName'."
}

$packedItemRef = @($sceneRef.settings.items | Where-Object { $_.source_uuid -eq $packedRef.uuid })
$plainItemRef  = @($sceneRef.settings.items | Where-Object { $_.source_uuid -eq $plainRef.uuid })
if ($packedItemRef.Count -ne 1) { throw "Expected one scene item for Browser 5, found $($packedItemRef.Count)." }
if ($plainItemRef.Count -ne 1)  { throw "Expected one scene item for Browser 7, found $($plainItemRef.Count)." }
$packedItemRef = $packedItemRef[0]
$plainItemRef  = $plainItemRef[0]

$viewerUrl = $packedRef.settings.url
if ($viewerUrl -ne $plainRef.settings.url) {
    throw "Reference Browser 5 and Browser 7 use different URLs; cannot treat them as one stream."
}

$globalAudioKeys = @('DesktopAudioDevice1', 'DesktopAudioDevice2', 'AuxAudioDevice1', 'AuxAudioDevice2')
foreach ($k in $globalAudioKeys) {
    if (-not ($ref.PSObject.Properties.Name -contains $k)) {
        throw "Reference collection is missing '$k'; refusing to guess its shape."
    }
}

# --- New uuids ---
# OBS writes plain lowercase hyphenated v4 uuids for every source, filter and item.
$uuidScene  = [guid]::NewGuid().ToString()
$uuidPacked = [guid]::NewGuid().ToString()
$uuidPlain  = [guid]::NewGuid().ToString()
$uuidFilter = [guid]::NewGuid().ToString()

# --- The shader filter ---
# Plugin-owned keys (override_entire_effect / from_file / shader_file_name) plus one
# key per uniform the shader declares. The reference proves that a uniform's name IS
# its settings key, and that a widget_type="info" uniform (this shader's "notes") is
# NOT written. Ordering follows the reference's BLOCKER filter, then the remaining
# uniforms in the shader's declaration order.
$filter = [pscustomobject]([ordered]@{
    'prev_ver'      = $PrevVer
    'name'          = $FilterName
    'uuid'          = $uuidFilter
    'id'            = 'shader_filter'
    'versioned_id'  = 'shader_filter'
    'settings'      = [pscustomobject]([ordered]@{
        'override_entire_effect' = $blockerRef.settings.override_entire_effect   # false == "Use Effect File (.effect)" OFF
        'from_file'              = $blockerRef.settings.from_file                # true  == "Load shader text from file" ON
        'shader_file_name'       = $ShaderFileName
        'split_point'            = 0.5      # shader default
        'limited_range'          = $false   # shader default
        'unmultiply'             = $false   # shader default
        'alpha_gain'             = 1.0      # shader default
        'alpha_lift'             = 0.0      # shader default
        'blank_right_half'       = $true    # shader default
        'debug_view'             = 0        # shader default ("Normal")
    })
    'mixers'            = $blockerRef.mixers
    'sync'              = $blockerRef.sync
    'flags'             = $blockerRef.flags
    'volume'            = $blockerRef.volume
    'balance'           = $blockerRef.balance
    'enabled'           = $true            # authored ON: the tester does not touch this
    'muted'             = $blockerRef.muted
    'push-to-mute'      = $blockerRef.'push-to-mute'
    'push-to-mute-delay' = $blockerRef.'push-to-mute-delay'
    'push-to-talk'      = $blockerRef.'push-to-talk'
    'push-to-talk-delay' = $blockerRef.'push-to-talk-delay'
    'hotkeys'           = [pscustomobject]([ordered]@{})
    'deinterlace_mode'  = $blockerRef.deinterlace_mode
    'deinterlace_field_order' = $blockerRef.deinterlace_field_order
    'monitoring_type'   = $blockerRef.monitoring_type
    'private_settings'  = [pscustomobject]([ordered]@{})
})

# --- The two browser sources ---
# Both are cloned from a real browser_source block so the key set is OBS's, not ours.
$packedSource = Copy-Deep $packedRef
$packedSource.name         = $PackedSrcName
$packedSource.uuid         = $uuidPacked
$packedSource.settings     = Copy-Deep $packedRef.settings          # url + width 3840 + height 1080
$packedSource.settings.url = $viewerUrl
$packedSource.filters      = @($filter)

# The plain source: same viewer URL, no shader filter, no crop. OBS omits the
# "filters" key entirely for a source with no filters, so drop it.
$plainSource = Copy-Deep $plainRef
$plainSource.name     = $PlainSrcName
$plainSource.uuid     = $uuidPlain
$plainSource.settings = Copy-Deep $plainRef.settings                # url + width 1920 + height 1080
$plainSource.settings.url = $viewerUrl
$plainSource.PSObject.Properties.Remove('filters')

# --- The scene items ---
# Transforms are the reference's own, so pos_rel / scale_rel / bounds_rel stay
# internally consistent with scale_ref {2560, 1440} and the 2560x1440 canvas.
$packedItem = Copy-Deep $packedItemRef
$packedItem.name        = $PackedSrcName
$packedItem.source_uuid = $uuidPacked
$packedItem.id          = 1
$packedItem.visible     = $true      # packed path shown by default

$plainItem = Copy-Deep $plainItemRef
$plainItem.name        = $PlainSrcName
$plainItem.source_uuid = $uuidPlain
$plainItem.id          = 2
$plainItem.visible     = $false      # the other half of the one manual toggle

# --- The scene ---
# One hide/show hotkey pair per item id, plus OBSBasic.SelectScene, exactly as the
# reference scenes do.
$scene = Copy-Deep $sceneRef
$scene.name = $SceneName
$scene.uuid = $uuidScene
$scene.settings = [pscustomobject]([ordered]@{
    'custom_size' = $sceneRef.settings.custom_size
    'id_counter'  = 2
    'items'       = @($packedItem, $plainItem)
    'notes'       = $sceneRef.settings.notes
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
    $collection | Add-Member -NotePropertyName $k -NotePropertyValue (Copy-Deep $ref.$k)
}
$collection | Add-Member -NotePropertyName 'sources'              -NotePropertyValue @($scene, $packedSource, $plainSource)
$collection | Add-Member -NotePropertyName 'groups'               -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'scene_order'          -NotePropertyValue @([pscustomobject]([ordered]@{ 'name' = $SceneName }))
$collection | Add-Member -NotePropertyName 'current_scene'        -NotePropertyValue $SceneName
$collection | Add-Member -NotePropertyName 'current_program_scene' -NotePropertyValue $SceneName
$collection | Add-Member -NotePropertyName 'canvases'             -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'current_transition'   -NotePropertyValue 'Fade'
$collection | Add-Member -NotePropertyName 'transition_duration'  -NotePropertyValue 300
$collection | Add-Member -NotePropertyName 'transitions'          -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'quick_transitions'    -NotePropertyValue (Copy-Deep $ref.quick_transitions)
$collection | Add-Member -NotePropertyName 'saved_projectors'     -NotePropertyValue @()
$collection | Add-Member -NotePropertyName 'preview_locked'       -NotePropertyValue $ref.preview_locked
$collection | Add-Member -NotePropertyName 'scaling_enabled'      -NotePropertyValue $ref.scaling_enabled
$collection | Add-Member -NotePropertyName 'scaling_level'        -NotePropertyValue $ref.scaling_level
$collection | Add-Member -NotePropertyName 'scaling_off_x'        -NotePropertyValue $ref.scaling_off_x
$collection | Add-Member -NotePropertyName 'scaling_off_y'        -NotePropertyValue $ref.scaling_off_y
$collection | Add-Member -NotePropertyName 'virtual-camera'       -NotePropertyValue (Copy-Deep $ref.'virtual-camera')

# modules: the reference's module state minus anything that references a scene or a
# window that will not exist in this collection.
$modules = Copy-Deep $ref.modules
$modules.'auto-scene-switcher' = [pscustomobject]([ordered]@{
    'interval'                 = $ref.modules.'auto-scene-switcher'.interval
    'non_matching_scene'       = ''
    'switch_if_not_matching'   = $false
    'active'                   = $false
    'switches'                 = @()
})
$collection | Add-Member -NotePropertyName 'modules'    -NotePropertyValue $modules
$collection | Add-Member -NotePropertyName 'resolution' -NotePropertyValue ([pscustomobject]([ordered]@{ 'x' = $CanvasW; 'y' = $CanvasH }))
$collection | Add-Member -NotePropertyName 'version'    -NotePropertyValue $ref.version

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
Write-Host ("  reference  : {0}" -f $ReferenceCollection)
Write-Host ("  sources    : {0}" -f (($collection.sources | ForEach-Object { $_.name }) -join ' | '))
Write-Host ("  scene items: {0}" -f (($scene.settings.items | ForEach-Object { "$($_.name) id=$($_.id) visible=$($_.visible) crop_right=$($_.crop_right)" }) -join ' | '))
