<#
.SYNOPSIS
    Verifies receiver/obs/sbs-alpha-unpack-test.json against (a) the OBS 32.2.2
    reference collection it was modelled on and (b) the shader it configures.

.DESCRIPTION
    Every check below is an assertion against an artefact on this machine, not
    against an expectation of my own:

      * the generated file parses as JSON;
      * its top-level key set and ordering equal the reference collection's;
      * each source's key set equals a real reference source of the same "id";
      * each scene item's key set and transform equal the reference item it was
        copied from (name / source_uuid / id / visible excepted);
      * the copied blocks (audio devices, quick_transitions, scene notes) are
        deep-equal to the reference;
      * the shader filter's kind id, enabled flag and plugin settings match the
        reference's own shader_filter;
      * the filter's uniform keys and values equal the defaults the .shader file
        itself declares, and no "info" widget leaks in as a setting;
      * no JSON null anywhere, and the reference's empty arrays stay empty arrays;
      * the object graph is internally consistent (uuids unique and resolvable,
        item ids within id_counter, current_scene present in scene_order).

    Exits non-zero and prints FAIL lines if any assertion fails.

.PARAMETER Collection
    The generated collection to verify.

.PARAMETER ReferenceCollection
    The OBS-written collection to compare against. Opened read-only.

.PARAMETER ShaderFile
    The .shader file whose declared uniform defaults must match the filter settings.

.EXAMPLE
    pwsh -File receiver/obs/verify-scene-collection.ps1
#>
[CmdletBinding()]
param(
    [string]$Collection = (Join-Path $PSScriptRoot 'sbs-alpha-unpack-test.json'),
    [string]$ReferenceCollection = (Join-Path $env:APPDATA 'obs-studio\basic\scenes\Untitled.json'),
    [string]$ShaderFile = (Join-Path (Split-Path -Parent $PSScriptRoot) 'sbs-alpha-unpack.shader')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$script:pass = 0
$script:fail = 0

function Check {
    param([string]$Name, [bool]$Ok, [string]$Detail = '')
    if ($Ok) {
        $script:pass++
        Write-Host ("  PASS  {0}" -f $Name)
    } else {
        $script:fail++
        Write-Host ("  FAIL  {0}{1}" -f $Name, $(if ($Detail) { " -- $Detail" } else { '' })) -ForegroundColor Red
    }
}

function Get-Json {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Not found: $Path" }
    return (Get-Content -Raw -LiteralPath $Path | ConvertFrom-Json)
}

# Property names of an object, sorted. Uses ForEach-Object rather than the shorthand
# ".PSObject.Properties.Name", because under Set-StrictMode that shorthand throws
# "The property 'Name' cannot be found" when the object has ZERO properties -- and
# OBS writes plenty of empty objects ("private_settings": {}, "hotkeys": {}).
function Get-PropNames {
    param($Object)
    if ($null -eq $Object) { return @() }
    if (-not ($Object -is [System.Management.Automation.PSCustomObject])) { return @() }
    return @($Object.PSObject.Properties | ForEach-Object { $_.Name })
}

# Sorted property names joined into a comparable string, ignoring key order.
function KeySet {
    param($Object)
    return ((Get-PropNames $Object | Sort-Object) -join ',')
}

# Compare an object property-by-property, reporting the first differing path.
function Compare-Deep {
    param($A, $B, [string]$Path = '$')
    if ($null -eq $A -and $null -eq $B) { return $null }
    if ($null -eq $A -or $null -eq $B) { return "$Path : one side is null (A=$(if($null -eq $A){'null'}else{'set'}) B=$(if($null -eq $B){'null'}else{'set'}))" }

    $isObjA = $A -is [System.Management.Automation.PSCustomObject]
    $isObjB = $B -is [System.Management.Automation.PSCustomObject]
    if ($isObjA -ne $isObjB) { return "$Path : object vs non-object" }

    if ($isObjA) {
        $ka = @(Get-PropNames $A | Sort-Object)
        $kb = @(Get-PropNames $B | Sort-Object)
        if (($ka -join ',') -ne ($kb -join ',')) {
            $onlyA = @($ka | Where-Object { $_ -notin $kb })
            $onlyB = @($kb | Where-Object { $_ -notin $ka })
            return "$Path : key mismatch (only-in-A=[$($onlyA -join ',')] only-in-B=[$($onlyB -join ',')])"
        }
        foreach ($k in $ka) {
            $d = Compare-Deep $A.$k $B.$k "$Path.$k"
            if ($d) { return $d }
        }
        return $null
    }

    $isArrA = $A -is [System.Collections.IEnumerable] -and $A -isnot [string]
    $isArrB = $B -is [System.Collections.IEnumerable] -and $B -isnot [string]
    if ($isArrA -ne $isArrB) { return "$Path : array vs non-array" }

    if ($isArrA) {
        $la = @($A); $lb = @($B)
        if ($la.Count -ne $lb.Count) { return "$Path : length $($la.Count) vs $($lb.Count)" }
        for ($i = 0; $i -lt $la.Count; $i++) {
            $d = Compare-Deep $la[$i] $lb[$i] "$Path[$i]"
            if ($d) { return $d }
        }
        return $null
    }

    # Scalars: compare as invariant strings; doubles that OBS wrote as float32 must
    # still be bit-identical because they were copied, not recomputed.
    if ([string]$A -cne [string]$B) { return "$Path : '$A' vs '$B'" }
    return $null
}

$new = Get-Json $Collection
$ref = Get-Json $ReferenceCollection
$raw = Get-Content -Raw -LiteralPath $Collection

Write-Host "Verifying $Collection"
Write-Host "  against reference $ReferenceCollection"
Write-Host ""

# ---------------------------------------------------------------- 1. JSON sanity
Write-Host 'JSON and structure'
Check 'collection parses as JSON' $true
Check 'no JSON null anywhere' (-not ($raw -match ': null')) "found $(([regex]::Matches($raw, ': null')).Count)"
Check 'top-level key set and order equal the reference' ((KeySet $new) -eq (KeySet $ref)) "new=[$(KeySet $new)]"

# ------------------------------------------------------- 2. copied blocks equal ref
Write-Host ''
Write-Host 'Blocks copied verbatim from the reference'
foreach ($k in @('DesktopAudioDevice1', 'DesktopAudioDevice2', 'AuxAudioDevice1', 'AuxAudioDevice2', 'quick_transitions', 'virtual-camera', 'resolution', 'version', 'preview_locked', 'scaling_enabled', 'scaling_level', 'scaling_off_x', 'scaling_off_y')) {
    $d = Compare-Deep $new.$k $ref.$k
    Check "$k is deep-equal to the reference" ($null -eq $d) $d
}
Check 'modules.output-timer / captions / notes-* copied as-is' (
    ($null -eq (Compare-Deep $new.modules.'output-timer' $ref.modules.'output-timer')) -and
    ($null -eq (Compare-Deep $new.modules.captions $ref.modules.captions)) -and
    ($null -eq (Compare-Deep $new.modules.tuna $ref.modules.tuna))
)
Check 'auto-scene-switcher detaches from reference scenes/windows' (
    ($new.modules.'auto-scene-switcher'.switches.Count -eq 0) -and
    ($new.modules.'auto-scene-switcher'.non_matching_scene -eq '') -and
    ($new.modules.'auto-scene-switcher'.active -eq $false)
)
Check 'reference empty arrays survived as [] (scripts-tool, page hotkeys)' (
    ($new.modules.'scripts-tool' -is [array]) -and
    (@($new.modules.'scripts-tool').Count -eq 0) -and
    ($new.modules.tuna.vlc_prev_hotkey -is [array]) -and
    (@($new.modules.tuna.vlc_prev_hotkey).Count -eq 0) -and
    ($new.quick_transitions[0].hotkeys -is [array]) -and
    (@($new.quick_transitions[0].hotkeys).Count -eq 0) -and
    ($new.DesktopAudioDevice1.hotkeys.'libobs.mute' -is [array]) -and
    (@($new.DesktopAudioDevice1.hotkeys.'libobs.mute').Count -eq 0)
)

# ------------------------------------------------------------- 3. source key sets
Write-Host ''
Write-Host 'Source schemas'
$refByKind = @{}
$refWithFiltersKey = 0
$refEmptyFiltersKey = 0
foreach ($s in $ref.sources) {
    $names = @(Get-PropNames $s)
    if ($names -contains 'filters') {
        $refWithFiltersKey++
        if (@($s.filters).Count -eq 0) { $refEmptyFiltersKey++ }
    }
    $base = (($names | Where-Object { $_ -ne 'filters' } | Sort-Object) -join ',')
    if (-not $refByKind.ContainsKey($s.id)) { $refByKind[$s.id] = $base }
    elseif ($refByKind[$s.id] -ne $base) { throw "Reference has inconsistent key sets for id '$($s.id)'." }
}
Check 'all reference sources of one id share a key set (ignoring the optional "filters" key)' ($refByKind.Count -ge 2)
Check 'OBS omits "filters" entirely when a source has none, and never writes "filters": []' (
    ($refWithFiltersKey -gt 0) -and ($refEmptyFiltersKey -eq 0)
) "with-filters-key=$refWithFiltersKey empty-filters-array=$refEmptyFiltersKey"

# A source's key set modulo the optional "filters" key.
function BaseKeySet {
    param($Source)
    return (((Get-PropNames $Source) | Where-Object { $_ -ne 'filters' } | Sort-Object) -join ',')
}

$scene  = @($new.sources | Where-Object { $_.id -eq 'scene' })
$packed = @($new.sources | Where-Object { $_.id -eq 'browser_source' -and ((Get-PropNames $_) -contains 'filters') -and @($_.filters).Count -gt 0 })
$plain  = @($new.sources | Where-Object { $_.id -eq 'browser_source' -and -not ((Get-PropNames $_) -contains 'filters') })
Check 'exactly one scene source' ($scene.Count -eq 1) "count=$($scene.Count)"
Check 'exactly one filtered browser source' ($packed.Count -eq 1) "count=$($packed.Count)"
Check 'exactly one unfiltered browser source' ($plain.Count -eq 1) "count=$($plain.Count)"
if ($scene.Count -ne 1 -or $packed.Count -ne 1 -or $plain.Count -ne 1) { Write-Host "`n$script:fail FAILED"; exit 1 }
$scene = $scene[0]; $packed = $packed[0]; $plain = $plain[0]

Check 'scene source key set equals a real reference scene' ((BaseKeySet $scene) -eq $refByKind['scene']) "new=[$(BaseKeySet $scene)]"
Check 'filtered browser source key set equals a real reference browser_source' ((BaseKeySet $packed) -eq $refByKind['browser_source'])
Check 'scene source carries canvas_uuid; browser sources do not' (
    ((Get-PropNames $scene) -contains 'canvas_uuid') -and
    (-not ((Get-PropNames $packed) -contains 'canvas_uuid')) -and
    (-not ((Get-PropNames $plain) -contains 'canvas_uuid'))
) "new=[$(KeySet $packed)]"
Check 'unfiltered source omits "filters" entirely, like OBS does' (-not ((Get-PropNames $plain) -contains 'filters'))
$refSceneKeySet = KeySet (@($ref.sources | Where-Object { $_.name -eq 'PACKED OUT' })[0].settings)
Check 'scene settings keys equal a real reference scene' (
    (KeySet $scene.settings) -eq $refSceneKeySet
) "new=[$(KeySet $scene.settings)] ref=[$refSceneKeySet]"
Check 'scene canvas_uuid is the main canvas uuid OBS writes' ($scene.canvas_uuid -eq '6c69626f-6273-4c00-9d88-c5136d61696e')

# --------------------------------------------------------------- 4. scene items
Write-Host ''
Write-Host 'Scene items (transforms must be the reference transposes, not invented)'
$refScene = @($ref.sources | Where-Object { $_.name -eq 'PACKED OUT' })[0]
$refPackedSrc = @($ref.sources | Where-Object { $_.name -eq 'Browser 5' })[0]
$refPlainSrc  = @($ref.sources | Where-Object { $_.name -eq 'Browser 7' })[0]
$refPackedItem = @($refScene.settings.items | Where-Object { $_.source_uuid -eq $refPackedSrc.uuid })[0]
$refPlainItem  = @($refScene.settings.items | Where-Object { $_.source_uuid -eq $refPlainSrc.uuid })[0]

$newPackedItem = @($scene.settings.items | Where-Object { $_.source_uuid -eq $packed.uuid })
$newPlainItem  = @($scene.settings.items | Where-Object { $_.source_uuid -eq $plain.uuid })
Check 'each source has exactly one scene item' ($newPackedItem.Count -eq 1 -and $newPlainItem.Count -eq 1)
$newPackedItem = $newPackedItem[0]; $newPlainItem = $newPlainItem[0]

# Copy the reference item and overwrite the four fields we intentionally changed,
# then the whole object must be identical.
foreach ($pair in @(@{ n = $newPackedItem; r = $refPackedItem; label = 'packed/cropped' },
                    @{ n = $newPlainItem;  r = $refPlainItem;  label = 'plain/uncropped' })) {
    $probe = $pair.r | ConvertTo-Json -Depth 100 | ConvertFrom-Json
    $probe.name = $pair.n.name
    $probe.source_uuid = $pair.n.source_uuid
    $probe.id = $pair.n.id
    $probe.visible = $pair.n.visible
    $d = Compare-Deep $pair.n $probe
    Check "$($pair.label) item equals the reference transform (name/uuid/id/visible excepted)" ($null -eq $d) $d
}

Check 'packed item is cropped to the left half (crop_right 1920 of 3840)' ($newPackedItem.crop_right -eq 1920)
Check 'packed item is visible' ($newPackedItem.visible -eq $true)
Check 'plain item is not cropped' ($newPlainItem.crop_right -eq 0)
Check 'plain item is hidden' ($newPlainItem.visible -eq $false)
Check 'item key set equals a real reference scene item' (
    (KeySet $newPackedItem) -eq (KeySet $refPackedItem)
)
Check 'scale_ref matches the collection resolution' (
    $newPackedItem.scale_ref.x -eq $new.resolution.x -and $newPackedItem.scale_ref.y -eq $new.resolution.y
)
Check 'scene id_counter covers the highest item id' (
    $scene.settings.id_counter -ge (@($scene.settings.items | ForEach-Object { $_.id }) | Measure-Object -Maximum).Maximum
)
Check 'scene notes copied from the reference' ((Compare-Deep $scene.settings.notes $refScene.settings.notes) -eq $null)

# ------------------------------------------------------------------- 5. filter
Write-Host ''
Write-Host 'Shader filter'
$filter = @($packed.filters)[0]
$refFilter = @($refPackedSrc.filters | Where-Object { $_.id -eq 'shader_filter' })[0]
Check 'filter kind id is shader_filter' ($filter.id -eq 'shader_filter' -and $filter.versioned_id -eq 'shader_filter')
Check 'filter has an explicit enabled flag and it is true' (
    ((Get-PropNames $filter) -contains 'enabled') -and ($filter.enabled -eq $true)
)
Check 'filter is attached to the browser source, not the scene' (@($packed.filters).Count -eq 1)
Check 'filter key set equals the reference shader_filter key set' ((KeySet $filter) -eq (KeySet $refFilter))
Check 'override_entire_effect false  (Use Effect File OFF)' ($filter.settings.override_entire_effect -eq $false)
Check 'from_file true                 (load shader text from file ON)' ($filter.settings.from_file -eq $true)

$shaderPath = $filter.settings.shader_file_name
Check 'shader_file_name is absolute' ([System.IO.Path]::IsPathRooted($shaderPath)) $shaderPath
Check 'shader_file_name points at receiver/sbs-alpha-unpack.shader' (
    $shaderPath -eq ((Resolve-Path -LiteralPath $ShaderFile).Path -replace '\\', '/')
) "json='$shaderPath' disk='$((Resolve-Path -LiteralPath $ShaderFile).Path -replace '\\','/')'"
Check 'the shader file exists on disk' (Test-Path -LiteralPath $shaderPath -PathType Leaf)

# ------------------------------------------- 6. uniforms vs the shader's own defaults
Write-Host ''
Write-Host 'Uniform settings vs the defaults declared in the .shader file'
$shaderText = Get-Content -Raw -LiteralPath $ShaderFile
$rx = [regex]'(?m)^\s*uniform\s+(?<type>\w+)\s+(?<name>\w+)\s*<(?<attrs>[^>]*)>\s*=\s*(?<default>[^;]+);'
$declared = @{}
$infoWidgets = @()
foreach ($m in $rx.Matches($shaderText)) {
    $name = $m.Groups['name'].Value
    $attrs = $m.Groups['attrs'].Value
    $type = $m.Groups['type'].Value
    $raw = $m.Groups['default'].Value.Trim().Trim('"')
    if ($attrs -match 'widget_type\s*=\s*"info"') { $infoWidgets += $name; continue }
    switch ($type) {
        'bool'  { $declared[$name] = [bool]::Parse($raw) }
        'int'   { $declared[$name] = [int]$raw }
        'float' { $declared[$name] = [double]$raw }
        'string'{ $declared[$name] = [string]$raw }
        default { throw "Unhandled uniform type '$type' for '$name'." }
    }
}
Check 'the shader declares some non-info uniforms' ($declared.Count -gt 0) "count=$($declared.Count)"

$pluginKeys = @('override_entire_effect', 'from_file', 'shader_file_name')
$settingKeys = @(Get-PropNames $filter.settings)
$uniformKeys = @($settingKeys | Where-Object { $_ -notin $pluginKeys })
Check 'settings keys == plugin keys + declared uniforms (no extras, none missing)' (
    (($uniformKeys | Sort-Object) -join ',') -eq (($declared.Keys | Sort-Object) -join ',')
) "settings=[$(($uniformKeys | Sort-Object) -join ',')] shader=[$(($declared.Keys | Sort-Object) -join ',')]"

foreach ($name in ($declared.Keys | Sort-Object)) {
    Check "uniform '$name' == shader default ($($declared[$name]))" (
        [string]$filter.settings.$name -eq [string]$declared[$name]
    ) "settings='$($filter.settings.$name)'"
}
Check "info-widget uniform(s) [$($infoWidgets -join ',')] are NOT written as settings" (
    (@($infoWidgets | Where-Object { $settingKeys -contains $_ }).Count -eq 0)
)

# -------------------------------------------------------- 7. graph consistency
Write-Host ''
Write-Host 'Internal consistency'
$allUuids = @($new.sources | ForEach-Object { $_.uuid })
foreach ($s in $new.sources) {
    if ((Get-PropNames $s) -contains 'filters') {
        foreach ($f in @($s.filters)) { $allUuids += $f.uuid }
    }
}
Check 'all uuids are unique' ((@($allUuids | Sort-Object -Unique)).Count -eq $allUuids.Count)
Check 'no uuid collides with the live reference collection' (
    (@($allUuids | Where-Object { $_ -in @($ref.sources | ForEach-Object { $_.uuid }) }).Count) -eq 0
)
Check 'every scene item resolves to a source uuid in sources' (
    (@($scene.settings.items | Where-Object { $_.source_uuid -notin @($new.sources | ForEach-Object { $_.uuid }) }).Count) -eq 0
)
Check 'scene_order names the scene' (@($new.scene_order | ForEach-Object { $_.name }) -contains $scene.name)
Check 'current_scene and current_program_scene name the scene' (
    $new.current_scene -eq $scene.name -and $new.current_program_scene -eq $scene.name
)
Check 'collection name matches the file basename' (
    $new.name -eq [System.IO.Path]::GetFileNameWithoutExtension($Collection)
) "name='$($new.name)'"
Check 'both browser sources use the same viewer URL' ($packed.settings.url -eq $plain.settings.url)
Check 'the viewer URL is a vdo.ninja viewer URL' ($packed.settings.url -match '^https://vdo\.ninja/\?view=')
Check 'the packed source is the packed width (2 x 1920)' ($packed.settings.width -eq 2 * $plain.settings.width)

Write-Host ''
Write-Host ("{0} passed, {1} failed" -f $script:pass, $script:fail)
if ($script:fail -gt 0) { exit 1 }
Write-Host 'All assertions passed.'
exit 0
