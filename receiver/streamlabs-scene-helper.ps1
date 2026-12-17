<#
.SYNOPSIS
    Adds one Spout2 Capture source per published Spout sender to a Streamlabs Desktop scene.

.DESCRIPTION
    Streamlabs Desktop 1.22.5 has no obs-websocket and no scripting. It does expose a local
    JSON-RPC API: newline-delimited JSON over the named pipe \\.\pipe\slobs (or loopback TCP
    127.0.0.1:28194). This script reads that API only — it never edits scene collection files.

    Dry run is the default: it prints the mutation calls it would send and changes nothing. A new
    scene has no id yet, so those planned calls show a placeholder scene resource and their ids
    are renumbered rather than matching the ids -Apply will use. Pass -Apply to actually create
    the scene and the sources.

    What it creates, once per sender:
        {"jsonrpc":"2.0","id":N,"method":"createAndAddSource","params":{
            "resource":"Scene[\"scene_<id>\"]",
            "args":["Spout Put <sender>","spout_capture",
                    {"spoutsenders":"<sender>","compositemode":3}]}}

    It never deletes, renames or reconfigures an existing source, never switches scenes or scene
    collections, never enables the websocket server and never reads the API token. Sources are
    pinned to the exact sender name; leaving "Use first available sender" is what makes two
    Spout2 Capture sources show the same stream.

    -SelfTest runs the whole mock scenario suite (dry run, apply, skips, errors, duplicate scenes,
    socket close, TCP transport) against a private mock pipe and exits 0. It never talks to
    Streamlabs and never opens the real pipe.

    Exit codes:
        0  done, or nothing to do
        2  cannot connect to Streamlabs Desktop
        3  unsupported build or feature (method not found, Spout2 Capture missing, async reply)
        4  ambiguous state (duplicate scene names, or the name differs only by case)
        5  the server rejected a call, a reply was malformed, or verification failed
       64  usage error

.EXAMPLE
    .\streamlabs-scene-helper.ps1 -Senders "spout-put-1,spout-put-2"

    Dry run: shows the calls for two senders.

.EXAMPLE
    .\streamlabs-scene-helper.ps1 -Senders "spout-put-1" -Apply

    Creates the "Spout Put Receiver" scene if needed and one pinned source for that sender.

.EXAMPLE
    .\streamlabs-scene-helper.ps1 -SelfTest

    Runs the mock harness; no Streamlabs Desktop required.
#>
[CmdletBinding()]
param(
    [switch]$Apply,
    [switch]$Help,
    [switch]$SelfTest,
    [switch]$Json,
    [switch]$Reuse,
    [string[]]$Senders,
    [string]$Scene = 'Spout Put Receiver',
    [string]$Pipe = 'slobs',
    [string]$Tcp,
    [int]$TimeoutMs = 5000,
    [int]$ConnectTimeoutMs = 2000,
    [switch]$MockServer,
    [string]$Scenario,
    [string]$Transcript,
    [string]$ReadyFile,
    [int]$TcpPort,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest
)

class HelperError : System.Exception {
    [string]$Kind
    HelperError([string]$Kind, [string]$Message) : base($Message) { $this.Kind = $Kind }
}

$script:MutationMethods = @('createScene', 'createAndAddSource', 'addSource')
$script:AllowedMethods = @(
    'getAvailableSourcesTypesList', 'getScenes', 'getSources', 'getSettings',
    'createScene', 'createAndAddSource', 'addSource'
)
# Methods the helper must never send. Kept explicit so the self-test can prove it.
$script:ForbiddenMethods = @(
    'updateSettings', 'setPropertiesFormData', 'removeScene', 'removeSource', 'removeItem',
    'clear', 'duplicate', 'makeSceneActive', 'load', 'auth', 'subscribe', 'unsubscribe'
)

# ---------------------------------------------------------------------------------------------
# Options and usage
# ---------------------------------------------------------------------------------------------

function Show-Usage {
    Write-Host @'
streamlabs-scene-helper.ps1 - add Spout2 Capture sources to one Streamlabs Desktop scene

Usage:
  powershell -NoProfile -ExecutionPolicy Bypass -File streamlabs-scene-helper.ps1 `
      -Senders <name>[,<name>...] [-Scene "Spout Put Receiver"] [-Pipe slobs | -Tcp 127.0.0.1:28194]
      [-Apply] [-Reuse] [-Json] [-TimeoutMs 5000] [-ConnectTimeoutMs 2000]

  powershell -NoProfile -ExecutionPolicy Bypass -File streamlabs-scene-helper.ps1 -SelfTest
  powershell -NoProfile -ExecutionPolicy Bypass -File streamlabs-scene-helper.ps1 -Help

Options:
  -Senders     Exact Spout sender names, comma separated. A name may contain spaces; surrounding
               whitespace is trimmed and a name cannot contain a comma. Required unless -SelfTest.
  -Scene       Scene to use or create. Default "Spout Put Receiver" (same as the app and Lua script).
  -Apply       Write the changes. Without it the script only prints what it would send. Each exact
               call is printed immediately before it is sent.
  -Reuse       When a sender is already captured in another scene, add that existing source to
               the target scene instead of creating a second capture source. Off by default.
  -Pipe        Named pipe name without the \\.\pipe\ prefix. Default "slobs".
  -Tcp         Loopback TCP instead of the pipe, e.g. 127.0.0.1:28194, localhost:28194 or
               [::1]:28194. Non-loopback addresses are refused (exit 64): Streamlabs' API is local.
  -Json        Print one JSON object instead of prose: {mode, scene, actions, errors}.
  -TimeoutMs   Per-request reply timeout. Default 5000.

Exit codes: 0 ok, 2 cannot connect, 3 unsupported build/feature, 4 ambiguous state,
            5 rejected/malformed/failed verification, 64 usage.

Safety:
  * Dry run by default. Nothing is created until -Apply.
  * Never edits files under %APPDATA%\slobs-client\SceneCollections or %APPDATA%\obs-studio.
  * Never deletes, renames or reconfigures an existing source, scene or filter.
  * Never changes the scene collection, never switches the active scene.
  * Never enables websockets and never reads the API token.
  * Idempotent: a sender already captured in the target scene is left alone.
'@
}

function ConvertFrom-OptionTokens {
    param($Options, [string[]]$Tokens)

    if ($null -eq $Tokens) { return $Options }
    $valueOptions = @('senders', 'scene', 'pipe', 'tcp', 'timeout', 'timeoutms', 'connect-timeout', 'connecttimeout')
    $i = 0
    while ($i -lt $Tokens.Count) {
        $token = [string]$Tokens[$i]
        $i++
        if ([string]::IsNullOrWhiteSpace($token)) { continue }

        $body = $token.TrimStart('-')
        $attached = $null
        $eq = $body.IndexOf('=')
        if ($eq -ge 0) {
            $attached = $body.Substring($eq + 1)
            $body = $body.Substring(0, $eq)
        }
        $name = $body.ToLowerInvariant()

        switch ($name) {
            'apply' { $Options.Apply = $true }
            'json' { $Options.Json = $true }
            'reuse' { $Options.Reuse = $true }
            'help' { $Options.Help = $true }
            'selftest' { $Options.SelfTest = $true }
            { $valueOptions -contains $_ } {
                $value = $attached
                if ($null -eq $value) {
                    if ($i -ge $Tokens.Count) { throw [HelperError]::new('Usage', "-$name needs a value") }
                    $value = [string]$Tokens[$i]
                    $i++
                }
                switch ($name) {
                    'senders' { $Options.SenderTokens += $value }
                    'scene' { $Options.Scene = $value }
                    'pipe' { $Options.Pipe = $value }
                    'tcp' { $Options.Tcp = $value }
                    { $_ -in @('timeout', 'timeoutms') } {
                        $parsed = 0
                        if (-not [int]::TryParse($value, [ref]$parsed)) {
                            throw [HelperError]::new('Usage', "-$name must be an integer, got '$value'")
                        }
                        $Options.TimeoutMs = $parsed
                    }
                    { $_ -in @('connect-timeout', 'connecttimeout') } {
                        $parsed = 0
                        if (-not [int]::TryParse($value, [ref]$parsed)) {
                            throw [HelperError]::new('Usage', "-$name must be an integer, got '$value'")
                        }
                        $Options.ConnectTimeoutMs = $parsed
                    }
                }
            }
            default { throw [HelperError]::new('Usage', "unknown option: $token") }
        }
    }
    return $Options
}

function Split-SenderList {
    # One rule in help, docs and parser: commas separate names. Spaces belong to the name, so
    # "stream one,stream two" is two names and never four. An empty entry is a typo, not a name to
    # silently drop, because silently dropping it could quietly skip a stream. Names are also
    # checked against the Spout limits here so a bad name never reaches a live mutation: the app's
    # C++ validator and the Lua script reject the same cases.
    param([string[]]$Tokens)
    $names = New-Object System.Collections.Generic.List[string]
    foreach ($token in @($Tokens)) {
        if ($null -eq $token) { continue }
        foreach ($part in ([string]$token).Split(',')) {
            $name = $part.Trim()
            if ($name.Length -eq 0) {
                throw [HelperError]::new('Usage', 'empty sender name in -Senders. Use comma-separated names, for example -Senders "stream one,stream two"; spaces inside a name are kept.')
            }
            if ($name -match '[\x00-\x1F\x7F]') {
                throw [HelperError]::new('Usage', "sender name '$name' contains control characters")
            }
            if ([System.Text.Encoding]::UTF8.GetByteCount($name) -gt 255) {
                throw [HelperError]::new('Usage', "sender name '$name' exceeds 255 bytes")
            }
            if ($name -ieq 'usefirstavailablesender') {
                throw [HelperError]::new('Usage', "sender '$name' is the Spout fallback sentinel 'usefirstavailablesender'; pass the exact sender name instead")
            }
            $names.Add($name)
        }
    }
    return $names.ToArray()
}

function Test-LoopbackHost {
    param([string]$HostName)
    if ($HostName -ieq 'localhost') { return $true }
    $address = $null
    if ([System.Net.IPAddress]::TryParse($HostName, [ref]$address)) {
        return [System.Net.IPAddress]::IsLoopback($address)
    }
    return $false
}

function Resolve-TcpEndpoint {
    # Streamlabs only listens on loopback. Accepting a remote host would just produce a confusing
    # connection failure, and suggesting it implies an API that can be driven from another machine.
    param([string]$Value)
    if ([string]::IsNullOrWhiteSpace($Value)) { return $null }

    $text = $Value.Trim()
    $hostName = '127.0.0.1'
    $portText = $null
    if ($text -match '^\[(.+)\]:(\d+)$') {
        $hostName = $matches[1]
        $portText = $matches[2]
    } elseif ($text -match '^([^:]+):(\d+)$') {
        $hostName = $matches[1]
        $portText = $matches[2]
    } elseif ($text -match '^\d+$') {
        $portText = $text
    } else {
        throw [HelperError]::new('Usage', "-Tcp expects host:port (for example 127.0.0.1:28194), [::1]:28194, or just a port; got '$Value'")
    }

    $port = 0
    if (-not [int]::TryParse($portText, [ref]$port) -or $port -lt 1 -or $port -gt 65535) {
        throw [HelperError]::new('Usage', "-Tcp port must be 1-65535; got '$portText'")
    }
    if (-not (Test-LoopbackHost $hostName)) {
        throw [HelperError]::new('Usage', "-Tcp only connects to loopback (127.0.0.1, ::1 or localhost); refusing '$hostName'. Streamlabs' local API is not reachable from another machine.")
    }
    return [pscustomobject]@{ Host = $hostName; Port = $port }
}

function Resolve-Options {
    $options = [ordered]@{
        Apply            = [bool]$Apply
        Json             = [bool]$Json
        Reuse            = [bool]$Reuse
        Help             = [bool]$Help
        SelfTest         = [bool]$SelfTest
        Senders          = @()
        SenderTokens     = @()
        Scene            = $Scene
        Pipe             = $Pipe
        Tcp              = $Tcp
        TcpEndpoint      = $null
        TimeoutMs        = $TimeoutMs
        ConnectTimeoutMs = $ConnectTimeoutMs
    }
    if ($null -ne $Senders) { $options.SenderTokens += $Senders }

    $options = ConvertFrom-OptionTokens -Options $options -Tokens $Rest

    $options.Senders = Split-SenderList -Tokens $options.SenderTokens
    $options.TcpEndpoint = Resolve-TcpEndpoint -Value ([string]$options.Tcp)

    if ([string]::IsNullOrWhiteSpace([string]$options.Scene)) { throw [HelperError]::new('Usage', 'scene name must not be empty') }
    if ([string]::IsNullOrWhiteSpace([string]$options.Pipe) -and $null -eq $options.TcpEndpoint) {
        throw [HelperError]::new('Usage', 'pipe name must not be empty')
    }
    if ($options.TimeoutMs -lt 100 -or $options.ConnectTimeoutMs -lt 100) { throw [HelperError]::new('Usage', 'timeouts must be at least 100 ms') }
    return $options
}

function Convert-KindToExitCode {
    param([string]$Kind)
    switch ($Kind) {
        'Connect' { return 2 }
        'Protocol' { return 3 }
        'Conflict' { return 4 }
        'Mutation' { return 5 }
        # A malformed reply or a rejected read is a failed call, not an unsupported feature:
        # the help and docs map those to exit 5.
        'Malformed' { return 5 }
        'Rejected' { return 5 }
        'Usage' { return 64 }
        default { return 5 }
    }
}

# ---------------------------------------------------------------------------------------------
# Wire helpers
# ---------------------------------------------------------------------------------------------

function ConvertTo-JsonLine {
    param($Object)
    return (ConvertTo-Json -InputObject $Object -Compress -Depth 12)
}

function New-RpcRequest {
    param([int]$Id, [string]$Method, [string]$Resource, [object[]]$Arguments)
    if ($null -eq $Arguments) { $Arguments = @() }
    return [ordered]@{
        jsonrpc = '2.0'
        id      = $Id
        method  = $Method
        params  = [ordered]@{ resource = $Resource; args = @($Arguments) }
    }
}

function Send-RpcLine {
    param($Stream, [string]$Line)
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($Line + "`n")
    $Stream.Write($bytes, 0, $bytes.Length)
    $Stream.Flush()
}

function Find-NewlineByte {
    param($Pending)
    for ($i = 0; $i -lt $Pending.Count; $i++) {
        if ($Pending[$i] -eq 10) { return $i }
    }
    return -1
}

function Read-RpcLine {
    # PipeStream has no ReadTimeout (CanTimeout is false), so the wait is done on an asynchronous
    # read task instead of on the stream. The pending buffer keeps bytes that arrived past the
    # newline for the next call.
    param($Stream, $Pending, [int]$TimeoutMs)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($true) {
        $index = Find-NewlineByte $Pending
        if ($index -ge 0) {
            $lineBytes = New-Object byte[] $index
            for ($i = 0; $i -lt $index; $i++) { $lineBytes[$i] = $Pending[$i] }
            $Pending.RemoveRange(0, $index + 1)
            $text = [System.Text.Encoding]::UTF8.GetString($lineBytes)
            if ($text.EndsWith("`r")) { $text = $text.Substring(0, $text.Length - 1) }
            return $text
        }
        if ($Pending.Count -gt 8MB) { throw [HelperError]::new('Malformed', 'reply line exceeded 8 MiB') }
        $remaining = $TimeoutMs - [int]$watch.ElapsedMilliseconds
        if ($remaining -le 0) {
            throw [HelperError]::new('Timeout', 'no reply from Streamlabs within the timeout, or the connection closed')
        }
        $chunk = New-Object byte[] 4096
        try {
            $readTask = $Stream.ReadAsync($chunk, 0, $chunk.Length)
            $finished = $readTask.Wait([Math]::Max(1, $remaining))
        } catch [System.AggregateException] {
            throw [HelperError]::new('Transport', 'Streamlabs closed the connection')
        } catch [System.NotSupportedException] {
            throw [HelperError]::new('Transport', 'this stream does not support asynchronous reads')
        }
        if (-not $finished) {
            throw [HelperError]::new('Timeout', 'no reply from Streamlabs within the timeout, or the connection closed')
        }
        $count = 0
        try { $count = $readTask.Result } catch [System.AggregateException] { throw [HelperError]::new('Transport', 'Streamlabs closed the connection') }
        if ($count -le 0) { throw [HelperError]::new('Transport', 'Streamlabs closed the connection') }
        for ($i = 0; $i -lt $count; $i++) { $Pending.Add($chunk[$i]) }
    }
}

function Connect-RpcClient {
    param($Options)
    $client = [pscustomobject]@{
        Stream    = $null
        Pending   = New-Object System.Collections.Generic.List[byte]
        Requests  = New-Object System.Collections.ArrayList
        NextId    = 0
        TimeoutMs = $Options.TimeoutMs
        Planned   = New-Object System.Collections.ArrayList
        PlannedId = 0
        Announce  = $null
    }

    try {
        if ($null -ne $Options.TcpEndpoint) {
            $endpoint = $Options.TcpEndpoint
            $tcpClient = New-Object System.Net.Sockets.TcpClient
            $connect = $tcpClient.ConnectAsync($endpoint.Host, $endpoint.Port)
            if (-not $connect.Wait($Options.ConnectTimeoutMs)) {
                $tcpClient.Close()
                throw [HelperError]::new('Connect', "Streamlabs is not answering on $($endpoint.Host):$($endpoint.Port)")
            }
            $client | Add-Member -NotePropertyName TcpClient -NotePropertyValue $tcpClient -Force
            $client.Stream = $tcpClient.GetStream()
        } else {
            $pipeStream = New-Object System.IO.Pipes.NamedPipeClientStream('.', [string]$Options.Pipe, [System.IO.Pipes.PipeDirection]::InOut, [System.IO.Pipes.PipeOptions]::Asynchronous)
            try {
                $pipeStream.Connect($Options.ConnectTimeoutMs)
            } catch [System.TimeoutException] {
                $pipeStream.Dispose()
                throw [HelperError]::new('Connect', "the \\.\pipe\$($Options.Pipe) pipe is busy or missing; is Streamlabs Desktop running?")
            }
            # ReadMode can only be set once the handle is connected.
            $pipeStream.ReadMode = [System.IO.Pipes.PipeTransmissionMode]::Byte
            $client | Add-Member -NotePropertyName PipeStream -NotePropertyValue $pipeStream -Force
            $client.Stream = $pipeStream
        }
    } catch [HelperError] {
        throw
    } catch {
        throw [HelperError]::new('Connect', "cannot reach Streamlabs Desktop: $($_.Exception.Message). Start Streamlabs Desktop, and in Settings > Developer make sure 'Named Pipe' is enabled (start with --adv-settings if that page is hidden).")
    }
    return $client
}

function Invoke-Rpc {
    param(
        $Client,
        [string]$Method,
        [string]$Resource,
        [object[]]$Arguments = @(),
        [string]$Context = 'read'
    )

    $attempt = 0
    while ($true) {
        $attempt++
        $Client.NextId++
        $request = New-RpcRequest -Id $Client.NextId -Method $Method -Resource $Resource -Arguments $Arguments
        $line = ConvertTo-JsonLine $request
        # LF is the frame delimiter; a newline inside the payload would split the request.
        if ($line.Contains("`n") -or $line.Contains("`r")) {
            throw [HelperError]::new('Protocol', 'a request would contain a newline; refusing to send it')
        }

        $record = [pscustomobject]@{ Id = $Client.NextId; Method = $Method; Resource = $Resource; Args = $Arguments; Line = $line; Context = $Context }
        $Client.Requests.Add($record) | Out-Null
        # Mutations are echoed before they are sent, so -Apply shows the exact bytes it commits
        # with no placeholder for ids that are only known after an earlier call returns.
        if ($Context -eq 'mutate' -and $null -ne $Client.Announce) { & $Client.Announce 'plan' $line }
        Send-RpcLine -Stream $Client.Stream -Line $line

        $pendingSubscription = $null
        while ($true) {
            try {
                $replyLine = Read-RpcLine -Stream $Client.Stream -Pending $Client.Pending -TimeoutMs $Client.TimeoutMs
            } catch [HelperError] {
                if ($pendingSubscription -ne $null -and $_.Exception.Kind -eq 'Timeout') {
                    throw [HelperError]::new('Protocol', "the app returned a promise subscription for '$Method' but never completed it")
                }
                throw
            }
            $reply = $null
            try {
                $reply = $replyLine | ConvertFrom-Json
            } catch {
                throw [HelperError]::new('Malformed', "Streamlabs sent a line that is not JSON: $replyLine")
            }

            $hasId = ($null -ne $reply) -and ($reply.PSObject.Properties.Match('id').Count -gt 0) -and ($null -ne $reply.id)
            if (-not $hasId) {
                $isEvent = ($null -ne $reply) -and ($reply.PSObject.Properties.Match('result').Count -gt 0) -and
                           ($null -ne $reply.result) -and ($reply.result.PSObject.Properties.Match('_type').Count -gt 0) -and
                           ([string]$reply.result._type -eq 'EVENT')
                if ($isEvent -and $pendingSubscription -ne $null -and [string]$reply.result.resourceId -eq [string]$pendingSubscription) {
                    $rejected = ($reply.result.PSObject.Properties.Match('isRejected').Count -gt 0) -and ([bool]$reply.result.isRejected)
                    if ($rejected) { throw [HelperError]::new('Mutation', "'$Method' failed: the app rejected the async work") }
                    if ($reply.result.PSObject.Properties.Match('data').Count -gt 0) { return $reply.result.data }
                    return $true
                }
                continue
            }
            if ([string]$reply.id -ne [string]$Client.NextId) { continue }

            if ($reply.PSObject.Properties.Match('error').Count -gt 0 -and $null -ne $reply.error) {
                $code = $null
                $message = ''
                if ($reply.error.PSObject.Properties.Match('code').Count -gt 0) { $code = [int]$reply.error.code }
                if ($reply.error.PSObject.Properties.Match('message').Count -gt 0) { $message = [string]$reply.error.message }

                if ($message -like '*API server is busy*' -and $attempt -lt 3) {
                    Start-Sleep -Milliseconds 500
                    break
                }
                if ($message -like '*Reached the limit of calls*' -and $attempt -lt 2) {
                    Start-Sleep -Milliseconds 1000
                    break
                }
                if ($message -like '*Authorization required*') {
                    throw [HelperError]::new('Protocol', 'the app asked for a token; this helper never uses the websocket API. Use the named pipe (default) instead.')
                }
                if ($code -eq -32601) {
                    throw [HelperError]::new('Protocol', "this Streamlabs build does not support '$Method' (METHOD_NOT_FOUND). $message")
                }
                if ($code -eq -32602 -or $message -like '*INVALID_PARAMS*') {
                    if ($Context -eq 'mutate') { throw [HelperError]::new('Mutation', "'$Method' was rejected: $message") }
                    throw [HelperError]::new('Rejected', "'$Method' was rejected: $message")
                }
                if ($Context -eq 'mutate') { throw [HelperError]::new('Mutation', "'$Method' failed: $message") }
                throw [HelperError]::new('Rejected', "'$Method' failed: $message")
            }

            $result = $null
            if ($reply.PSObject.Properties.Match('result').Count -gt 0) { $result = $reply.result }

            $isSubscription = ($null -ne $result) -and ($result.PSObject.Properties.Match('_type').Count -gt 0) -and ([string]$result._type -eq 'SUBSCRIPTION')
            if ($isSubscription) {
                $pendingSubscription = [string]$result.resourceId
                continue
            }
            return $result
        }
    }
}

# ---------------------------------------------------------------------------------------------
# Helper logic
# ---------------------------------------------------------------------------------------------

function Get-NodeSourceIds {
    # Any array-valued field may hold child nodes (items, children, nodes). Only follow objects
    # that look like scene nodes so transforms and other data are not walked.
    param($Nodes)
    $ids = New-Object System.Collections.Generic.List[string]
    if ($null -eq $Nodes) { return $ids }

    $stack = New-Object System.Collections.Stack
    foreach ($node in @($Nodes)) { if ($null -ne $node) { $stack.Push($node) } }

    while ($stack.Count -gt 0) {
        $node = $stack.Pop()
        if ($node.PSObject.Properties.Match('sourceId').Count -gt 0) {
            $sourceId = [string]$node.sourceId
            if (-not [string]::IsNullOrWhiteSpace($sourceId)) { $ids.Add($sourceId) }
        }
        foreach ($property in $node.PSObject.Properties) {
            $value = $property.Value
            if ($null -eq $value -or $value -is [string]) { continue }
            if ($value -is [System.Collections.IEnumerable]) {
                foreach ($child in $value) {
                    if ($child -is [System.Management.Automation.PSCustomObject] -and
                        $child.PSObject.Properties.Match('sourceId').Count -gt 0) {
                        $stack.Push($child)
                    }
                }
            }
        }
    }
    return $ids
}

function Get-SourceResourceId {
    param($Source)
    if ($Source.PSObject.Properties.Match('resourceId').Count -gt 0 -and -not [string]::IsNullOrWhiteSpace([string]$Source.resourceId)) {
        return [string]$Source.resourceId
    }
    # Fallback only: the live app always returns resourceId, and ids must be echoed verbatim.
    return 'Source["' + [string]$Source.sourceId + '"]'
}

function Get-StoredSetting {
    param($Settings, [string]$Name)
    if ($null -eq $Settings) { return $null }
    if ($Settings.PSObject.Properties.Match($Name).Count -gt 0) { return $Settings.$Name }
    return $null
}

function New-PlannedRequest {
    param($Client, [string]$Method, [string]$Resource, [object[]]$Arguments)
    $Client.PlannedId++
    $line = ConvertTo-JsonLine (New-RpcRequest -Id $Client.PlannedId -Method $Method -Resource $Resource -Arguments $Arguments)
    $Client.Planned.Add([pscustomobject]@{ Id = $Client.PlannedId; Method = $Method; Line = $line }) | Out-Null
    return $line
}

function Invoke-HelperCore {
    param($Options, [scriptblock]$Log)

    $state = [pscustomobject]@{
        ExitCode        = 0
        Mode            = $(if ($Options.Apply) { 'apply' } else { 'dry-run' })
        SceneName       = [string]$Options.Scene
        SceneAction     = $null
        SceneId         = $null
        SceneResourceId = $null
        Actions         = New-Object System.Collections.ArrayList
        Warnings        = New-Object System.Collections.ArrayList
        Errors          = New-Object System.Collections.ArrayList
        Requests        = New-Object System.Collections.ArrayList
        PlannedRequests = New-Object System.Collections.ArrayList
    }
    $client = $null

    try {
        & $Log 'info' ('Mode: {0}. {1}' -f $state.Mode, $(if ($Options.Apply) { 'Mutations are allowed.' } else { 'Nothing will be written; pass -Apply to commit.' }))

        $client = Connect-RpcClient -Options $Options
        $client.Announce = $Log
        $state.Requests = $client.Requests
        $state.PlannedRequests = $client.Planned

        # 1. Preflight: is the Spout2 Capture plugin present in this build?
        $types = @(Invoke-Rpc -Client $client -Method 'getAvailableSourcesTypesList' -Resource 'SourcesService' -Arguments @())
        $hasSpout = @($types | Where-Object { $null -ne $_ -and [string]$_.value -eq 'spout_capture' }).Count -gt 0
        if (-not $hasSpout) {
            throw [HelperError]::new('Protocol', 'this Streamlabs build has no "Spout2 Capture" source (spout_capture). Update the app or restore its win-spout plugin.')
        }

        # 2. Scenes: the target must be unique, and a case-different name is ambiguous rather
        #    than a reason to create a near-duplicate scene.
        $scenes = @(Invoke-Rpc -Client $client -Method 'getScenes' -Resource 'ScenesService' -Arguments @())
        $exact = @($scenes | Where-Object { $null -ne $_ -and [string]$_.name -ceq $state.SceneName })
        $caseOnly = @($scenes | Where-Object { $null -ne $_ -and [string]$_.name -ieq $state.SceneName -and [string]$_.name -cne $state.SceneName })
        if ($exact.Count -gt 1) {
            $ids = ($exact | ForEach-Object { [string]$_.id }) -join ', '
            throw [HelperError]::new('Conflict', "there are $($exact.Count) scenes named '$($state.SceneName)' ($ids). Rename or delete one in Streamlabs, then re-run.")
        }
        if ($exact.Count -eq 0 -and $caseOnly.Count -gt 0) {
            $name = [string]$caseOnly[0].name
            throw [HelperError]::new('Conflict', "a scene named '$name' exists but differs in case from '$($state.SceneName)'. Match the existing name or rename it; the helper will not create a near-duplicate.")
        }
        $target = $null
        if ($exact.Count -eq 1) { $target = $exact[0] }

        # 3. Existing sources: settings are the only reliable binding (display names are cosmetic),
        #    but a source name is still checked when a new source would reuse it.
        $sources = @(Invoke-Rpc -Client $client -Method 'getSources' -Resource 'SourcesService' -Arguments @())
        $sourceByName = New-Object System.Collections.Hashtable ([System.StringComparer]::Ordinal)
        foreach ($source in $sources) {
            if ($null -eq $source) { continue }
            $existingName = [string]$source.name
            if ($existingName.Length -gt 0 -and -not $sourceByName.ContainsKey($existingName)) {
                $sourceByName[$existingName] = $source
            }
        }
        $spoutSources = @($sources | Where-Object { $null -ne $_ -and [string]$_.type -ceq 'spout_capture' })
        $senderOf = @{}
        $modeOf = @{}
        foreach ($source in $spoutSources) {
            $sourceId = [string]$source.sourceId
            $settings = Invoke-Rpc -Client $client -Method 'getSettings' -Resource (Get-SourceResourceId $source) -Arguments @()
            $senderOf[$sourceId] = [string](Get-StoredSetting $settings 'spoutsenders')
            $modeOf[$sourceId] = Get-StoredSetting $settings 'compositemode'
        }
        $sceneSourceIds = @()
        if ($null -ne $target) { $sceneSourceIds = @(Get-NodeSourceIds $target.nodes) }

        # 4. Plan one action per sender. Identity is (target scene, spoutsenders value). Sender
        #    names are matched exactly (case-sensitive), matching the app's C++/Lua validation and
        #    the literal value the Spout2 Capture setting stores.
        $senders = New-Object System.Collections.Generic.List[string]
        $seenSenders = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
        foreach ($candidate in @($Options.Senders)) {
            $name = ([string]$candidate).Trim()
            if ($name.Length -eq 0) { continue }
            if ($seenSenders.Add($name)) { $senders.Add($name) }
        }
        $actions = New-Object System.Collections.ArrayList
        foreach ($sender in $senders) {
            $action = [pscustomobject]@{ sender = [string]$sender; action = 'create'; sourceId = $null; reason = ''; nameCollision = $false }
            $inScene = @()
            $elsewhere = @()
            foreach ($sourceId in $senderOf.Keys) {
                $bound = [string]$senderOf[$sourceId]
                if ([string]::IsNullOrWhiteSpace($bound)) { continue }
                if ($bound -cne $sender) { continue }
                if ($sceneSourceIds -contains $sourceId) { $inScene += $sourceId } else { $elsewhere += $sourceId }
            }
            if ($inScene.Count -gt 0) {
                $action.action = 'skip'
                $action.sourceId = $inScene[0]
                $action.reason = 'already captured in this scene'
                $storedMode = $modeOf[$inScene[0]]
                if ($null -ne $storedMode -and [int]$storedMode -ne 3) {
                    $state.Warnings.Add("'$sender' is already captured by $($inScene[0]) with stored compositemode $storedMode (expected 3). The helper leaves it alone; set Composite mode to Default in Streamlabs.") | Out-Null
                    $action.reason = "$($action.reason); stored compositemode $storedMode (expected 3)"
                }
            } elseif ($elsewhere.Count -gt 0 -and $Options.Reuse) {
                $action.action = 'reuse'
                $action.sourceId = $elsewhere[0]
                $action.reason = 'existing capture source in another scene'
                $storedMode = $modeOf[$elsewhere[0]]
                if ($null -ne $storedMode -and [int]$storedMode -ne 3) {
                    $state.Warnings.Add("'$sender' is already captured by $($elsewhere[0]) with stored compositemode $storedMode (expected 3). Reusing it leaves that mode; set Composite mode to Default in Streamlabs.") | Out-Null
                    $action.reason = "$($action.reason); stored compositemode $storedMode (expected 3)"
                }
            } else {
                $action.action = 'create'
                $plannedName = '{0} {1}' -f $state.SceneName, $sender
                $collision = $null
                if ($sourceByName.ContainsKey($plannedName)) { $collision = $sourceByName[$plannedName] }
                $collisionId = if ($null -ne $collision) { [string]$collision.sourceId } else { '' }
                if ($null -ne $collision -and -not ($elsewhere -contains $collisionId)) {
                    # The planned display name is taken by a source that is not this sender's
                    # existing capture. Refuse to create a duplicate name and leave it untouched.
                    $action.action = 'skip'
                    $action.sourceId = $collisionId
                    $action.nameCollision = $true
                    $action.reason = "a source named '$plannedName' already exists (source $collisionId) but is not pinned to this sender; refusing to create a duplicate name"
                    $state.Warnings.Add("'$sender' skipped: a source named '$plannedName' already exists (source $collisionId) and is not pinned to this sender. Rename or remove it in Streamlabs, or use another -Scene.") | Out-Null
                } elseif ($elsewhere.Count -gt 0) {
                    $action.reason = "a source for this sender already exists elsewhere ($($elsewhere[0])); a second capture source will be created unless you pass -Reuse"
                    $state.Warnings.Add("'$sender' is already captured by $($elsewhere[0]) in another scene; creating a second Spout2 Capture source for it (pass -Reuse to add the existing source instead).") | Out-Null
                }
            }
            $actions.Add($action) | Out-Null
        }
        $state.Actions = $actions

        if ($null -ne $target) {
            $state.SceneAction = 'existing'
            $state.SceneId = [string]$target.id
            $state.SceneResourceId = [string]$target.resourceId
        } else {
            $state.SceneAction = 'create'
        }

        & $Log 'info' ('Scene: "{0}" - {1}.' -f $state.SceneName, $(if ($state.SceneAction -eq 'create') { 'will be created' } else { "already exists ($($state.SceneResourceId))" }))

        if (-not $Options.Apply) {
            # Dry run: render the exact calls, send none. A new scene has no id yet, so the
            # createAndAddSource resource is a visible placeholder rather than a guess.
            if ($state.SceneAction -eq 'create') {
                [void](New-PlannedRequest -Client $client -Method 'createScene' -Resource 'ScenesService' -Arguments @($state.SceneName))
            }
            $plannedSceneResource = $state.SceneResourceId
            if ([string]::IsNullOrWhiteSpace($plannedSceneResource)) { $plannedSceneResource = 'Scene["(new scene)"]' }
            foreach ($action in $actions) {
                switch ($action.action) {
                    'create' { [void](New-PlannedRequest -Client $client -Method 'createAndAddSource' -Resource $plannedSceneResource -Arguments @(('{0} {1}' -f $state.SceneName, $action.sender), 'spout_capture', ([ordered]@{ spoutsenders = $action.sender; compositemode = 3 }))) }
                    'reuse' { [void](New-PlannedRequest -Client $client -Method 'addSource' -Resource $plannedSceneResource -Arguments @($action.sourceId, @{})) }
                }
            }
            foreach ($action in $actions) {
                $line = switch ($action.action) {
                    'skip' { '  {0} -> skipped ({1}): {2}' -f $action.sender, $action.sourceId, $action.reason }
                    'reuse' { '  {0} -> would add existing source {1} to this scene' -f $action.sender, $action.sourceId }
                    default { '  {0} -> would create "Spout2 Capture" pinned to this sender' -f $action.sender }
                }
                & $Log 'info' $line
            }
            foreach ($warning in $state.Warnings) { & $Log 'warn' $warning }
            & $Log 'info' 'Planned calls (nothing sent):'
            foreach ($planned in $client.Planned) { & $Log 'plan' $planned.Line }
            & $Log 'info' 'Dry run: no changes were made. Re-run with -Apply to send these calls.'
            return $state
        }

        foreach ($warning in $state.Warnings) { & $Log 'warn' $warning }
        & $Log 'info' 'Apply: each exact JSON-RPC call is printed immediately before it is sent.'

        # 6. Apply. Reads and writes are separate: every decision above came from reads.
        if ($state.SceneAction -eq 'create') {
            $createdScene = Invoke-Rpc -Client $client -Method 'createScene' -Resource 'ScenesService' -Arguments @($state.SceneName) -Context 'mutate'
            if ($null -eq $createdScene -or [string]::IsNullOrWhiteSpace([string]$createdScene.resourceId)) {
                throw [HelperError]::new('Mutation', 'createScene did not return a scene resourceId; stop and check the app state')
            }
            $state.SceneAction = 'created'
            $state.SceneId = [string]$createdScene.id
            $state.SceneResourceId = [string]$createdScene.resourceId
        }

        foreach ($action in $actions) {
            if ($action.action -eq 'skip') {
                & $Log 'info' ('  {0} -> skipped ({1}): {2}' -f $action.sender, $action.sourceId, $action.reason)
                continue
            }
            if ($action.action -eq 'reuse') {
                $item = Invoke-Rpc -Client $client -Method 'addSource' -Resource $state.SceneResourceId -Arguments @($action.sourceId, @{}) -Context 'mutate'
                if ($null -ne $item -and $item.PSObject.Properties.Match('sourceId').Count -gt 0) { $action.sourceId = [string]$item.sourceId }
                $action.action = 'reused'
                & $Log 'info' ('  {0} -> reused source {1}' -f $action.sender, $action.sourceId)
                continue
            }
            $settings = [ordered]@{ spoutsenders = $action.sender; compositemode = 3 }
            $sourceName = ('{0} {1}' -f $state.SceneName, $action.sender)
            $item = Invoke-Rpc -Client $client -Method 'createAndAddSource' -Resource $state.SceneResourceId -Arguments @($sourceName, 'spout_capture', $settings) -Context 'mutate'
            if ($null -eq $item -or [string]::IsNullOrWhiteSpace([string]$item.sourceId)) {
                throw [HelperError]::new('Mutation', "createAndAddSource returned no sourceId for '$($action.sender)'")
            }
            $action.sourceId = [string]$item.sourceId
            $action.action = 'created'
            & $Log 'info' ('  {0} -> created source {1}' -f $action.sender, $action.sourceId)
        }

        # 7. Verify by re-reading, not by trusting the mutation replies.
        $after = @(Invoke-Rpc -Client $client -Method 'getScenes' -Resource 'ScenesService' -Arguments @())
        $afterScene = @($after | Where-Object { $null -ne $_ -and [string]$_.id -ceq $state.SceneId })
        if ($afterScene.Count -ne 1) {
            throw [HelperError]::new('Mutation', "the scene could not be read back after apply (id '$($state.SceneId)')")
        }
        $idsAfter = @(Get-NodeSourceIds $afterScene[0].nodes)
        foreach ($action in $actions) {
            if ($action.action -eq 'skip') { continue }
            if ($action.sourceId -and -not ($idsAfter -contains $action.sourceId)) {
                throw [HelperError]::new('Mutation', "source $($action.sourceId) for '$($action.sender)' is not in scene '$($state.SceneName)' after apply")
            }
            if ($action.action -eq 'created') {
                # The item reply carries a SceneItem resourceId, not a Source one; the documented
                # Source["<sourceId>"] form is what getSettings takes.
                $sourceResource = 'Source["' + $action.sourceId + '"]'
                $settingsAfter = Invoke-Rpc -Client $client -Method 'getSettings' -Resource $sourceResource -Arguments @()
                $senderAfter = [string](Get-StoredSetting $settingsAfter 'spoutsenders')
                if ($senderAfter -cne $action.sender) {
                    throw [HelperError]::new('Mutation', "verification failed: source $($action.sourceId) is pinned to '$senderAfter', expected '$($action.sender)'")
                }
                $modeAfter = Get-StoredSetting $settingsAfter 'compositemode'
                if ($null -ne $modeAfter -and [int]$modeAfter -ne 3) {
                    $state.Warnings.Add("source $($action.sourceId) stored compositemode $modeAfter instead of 3; set Composite mode to Default in Streamlabs.") | Out-Null
                    $action.reason = (@($action.reason, "stored compositemode $modeAfter (expected 3)") | Where-Object { $_ }) -join '; '
                }
            }
        }
        $appliedCount = @($actions | Where-Object { $_.action -ne 'skip' }).Count
        $totalCount = @($actions | Where-Object { -not $_.nameCollision }).Count
        & $Log 'info' ('Done. Applied {0} change(s); scene "{1}" now carries {2} requested pinned Spout2 Capture source(s).' -f $appliedCount, $state.SceneName, $totalCount)
        return $state
    } catch [HelperError] {
        $state.ExitCode = Convert-KindToExitCode $_.Exception.Kind
        $state.Errors.Add($_.Exception.Message) | Out-Null
        & $Log 'error' $_.Exception.Message
        return $state
    } catch {
        $state.ExitCode = 5
        $state.Errors.Add($_.Exception.Message) | Out-Null
        & $Log 'error' ("unexpected failure: " + $_.Exception.Message)
        return $state
    } finally {
        if ($null -ne $client -and $null -ne $client.Stream) {
            try { $client.Stream.Dispose() } catch { }
        }
    }
}

function New-ConsoleLog {
    return {
        param($Level, $Message)
        switch ($Level) {
            'error' { Write-Host ("error: " + $Message) -ForegroundColor Red }
            'warn' { Write-Host ("warning: " + $Message) -ForegroundColor Yellow }
            'plan' { Write-Host ("  " + $Message) -ForegroundColor DarkGray }
            default { Write-Host $Message }
        }
    }
}

function Write-StateAsJson {
    # Shape follows the plan: {mode, scene, actions[], errors[]}. Warnings live in the affected
    # action's reason rather than a fifth top-level key, so consumers have one contract to read.
    param($State)
    $payload = [ordered]@{
        mode    = $State.Mode
        scene   = [ordered]@{ name = $State.SceneName; action = $State.SceneAction; id = $State.SceneId; resourceId = $State.SceneResourceId }
        actions = @($State.Actions | ForEach-Object { [ordered]@{ sender = $_.sender; action = $_.action; sourceId = $_.sourceId; reason = $_.reason } })
        errors  = @($State.Errors)
    }
    Write-Output (ConvertTo-Json -InputObject $payload -Depth 8)
}

# ---------------------------------------------------------------------------------------------
# Mock server (test harness only)
# ---------------------------------------------------------------------------------------------

function Get-ScenarioValue {
    param($ScenarioObject, [string]$Name, $Default)
    if ($null -eq $ScenarioObject) { return $Default }
    if ($ScenarioObject.PSObject.Properties.Match($Name).Count -eq 0) { return $Default }
    $value = $ScenarioObject.$Name
    if ($null -eq $value) { return $Default }
    return $value
}

function New-MockSceneHelper {
    param($Scene)
    $resource = 'Scene["' + [string]$Scene.id + '"]'
    $nodes = New-Object System.Collections.ArrayList
    $index = 0
    foreach ($sourceId in @($Scene.nodeSourceIds)) {
        $index++
        $nodes.Add([pscustomobject]@{
            sourceId    = [string]$sourceId
            sceneItemId = ('item_{0}_{1}' -f $Scene.id, $index)
            name        = 'item'
            sceneNodeType = 'item'
        }) | Out-Null
    }
    return [pscustomobject]@{ _type = 'HELPER'; resourceId = $resource; id = [string]$Scene.id; name = [string]$Scene.name; nodes = @($nodes) }
}

function New-MockSourceHelper {
    param($Source)
    return [pscustomobject]@{
        _type      = 'HELPER'
        resourceId = 'Source["' + [string]$Source.sourceId + '"]'
        sourceId   = [string]$Source.sourceId
        name       = [string]$Source.name
        type       = [string]$Source.type
    }
}

function Invoke-MockServer {
    param($PipeName, [int]$Port, $ScenarioObject, [string]$TranscriptPath, [string]$ReadyPath)

    $scenes = New-Object System.Collections.ArrayList
    $sources = New-Object System.Collections.ArrayList
    foreach ($scene in @(Get-ScenarioValue $ScenarioObject 'scenes' @())) {
        $scenes.Add([pscustomobject]@{ id = [string]$scene.id; name = [string]$scene.name; nodeSourceIds = (New-Object System.Collections.ArrayList) }) | Out-Null
        foreach ($sourceId in @(Get-ScenarioValue $scene 'nodeSourceIds' @())) { $scenes[$scenes.Count - 1].nodeSourceIds.Add([string]$sourceId) | Out-Null }
    }
    foreach ($source in @(Get-ScenarioValue $ScenarioObject 'sources' @())) {
        $sources.Add([pscustomobject]@{ sourceId = [string]$source.sourceId; name = [string]$source.name; type = [string]$source.type; settings = (Get-ScenarioValue $source 'settings' ([pscustomobject]@{})) }) | Out-Null
    }

    $busyLeft = @{}
    $busy = Get-ScenarioValue $ScenarioObject 'busy' $null
    if ($null -ne $busy) {
        foreach ($property in $busy.PSObject.Properties) { $busyLeft[$property.Name] = [int]$property.Value }
    }
    $errors = Get-ScenarioValue $ScenarioObject 'errors' $null
    $subscriptions = Get-ScenarioValue $ScenarioObject 'subscription' $null
    $closeOn = @(Get-ScenarioValue $ScenarioObject 'closeOn' @())
    $silentOn = @(Get-ScenarioValue $ScenarioObject 'silentOn' @())
    $malformedOn = @(Get-ScenarioValue $ScenarioObject 'malformedOn' @())
    $injectEvent = [bool](Get-ScenarioValue $ScenarioObject 'injectEvent' $false)
    $omitSpoutType = [bool](Get-ScenarioValue $ScenarioObject 'omitSpoutType' $false)
    $counters = @{ Scene = 0; Source = 0; Item = 0; Event = 0; Injected = $false }

    $tcpClient = $null
    $listener = $null
    $stream = $null
    try {
        if ($Port -gt 0) {
            $listener = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, $Port)
            $listener.Start()
            [System.IO.File]::WriteAllText($ReadyPath, 'ready')
            $tcpClient = $listener.AcceptTcpClient()
            $stream = $tcpClient.GetStream()
        } else {
            $stream = New-Object System.IO.Pipes.NamedPipeServerStream(
                $PipeName,
                [System.IO.Pipes.PipeDirection]::InOut,
                1,
                [System.IO.Pipes.PipeTransmissionMode]::Byte,
                [System.IO.Pipes.PipeOptions]::Asynchronous)
            [System.IO.File]::WriteAllText($ReadyPath, 'ready')
            $stream.WaitForConnection()
        }
        $serverPending = New-Object System.Collections.Generic.List[byte]

        while ($true) {
            $requestLine = $null
            try {
                $requestLine = Read-RpcLine -Stream $stream -Pending $serverPending -TimeoutMs 15000
            } catch {
                break
            }
            if ($null -eq $requestLine -or $requestLine.Length -eq 0) { break }
            [System.IO.File]::AppendAllText($TranscriptPath, (ConvertTo-JsonLine ([ordered]@{ dir = 'in'; line = $requestLine })) + "`n")

            $request = $null
            try { $request = $requestLine | ConvertFrom-Json } catch {
                Send-RpcLine -Stream $stream -Line (ConvertTo-JsonLine ([ordered]@{ jsonrpc = '2.0'; id = $null; error = [ordered]@{ code = -32700; message = 'PARSE_ERROR' } }))
                continue
            }
            $method = [string]$request.method
            $id = $request.id

            if ($malformedOn -contains $method) {
                $badLine = 'not-json reply for ' + $method
                Send-RpcLine -Stream $stream -Line $badLine
                [System.IO.File]::AppendAllText($TranscriptPath, (ConvertTo-JsonLine ([ordered]@{ dir = 'out'; line = $badLine })) + "`n")
                continue
            }

            if ($injectEvent -and -not $counters.Injected) {
                $counters.Injected = $true
                $counters.Event++
                Send-RpcLine -Stream $stream -Line (ConvertTo-JsonLine ([ordered]@{
                    jsonrpc = '2.0'
                    result  = [ordered]@{ _type = 'EVENT'; emitter = 'STREAM'; resourceId = 'ScenesService.sceneSwitched'; data = [ordered]@{ id = 'scene_other'; name = 'Other' } }
                }))
            }

            if ($closeOn -contains $method) { break }
            if ($silentOn -contains $method) { continue }

            $reply = $null
            $thenEvent = $false
            $thenEventData = $null

            if ($busyLeft.ContainsKey($method) -and $busyLeft[$method] -gt 0) {
                $busyLeft[$method]--
                $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; error = [ordered]@{ code = -32603; message = 'INTERNAL_JSON_RPC_ERROR API server is busy. Try again later' } }
            } elseif ($null -ne $errors -and $errors.PSObject.Properties.Match($method).Count -gt 0) {
                $errorSpec = $errors.$method
                $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; error = [ordered]@{ code = [int]$errorSpec.code; message = [string]$errorSpec.message } }
            } else {
                switch ($method) {
                    'getAvailableSourcesTypesList' {
                        $types = New-Object System.Collections.ArrayList
                        if (-not $omitSpoutType) { $types.Add([ordered]@{ description = 'Spout2 capture'; value = 'spout_capture' }) | Out-Null }
                        $types.Add([ordered]@{ description = 'Color Source'; value = 'color_source' }) | Out-Null
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = @($types) }
                    }
                    'getScenes' { $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = @($scenes | ForEach-Object { New-MockSceneHelper $_ }) } }
                    'getSources' { $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = @($sources | ForEach-Object { New-MockSourceHelper $_ }) } }
                    'getSettings' {
                        $match = [regex]::Match([string]$request.params.resource, 'Source\["([^"]+)"\]')
                        $settings = [pscustomobject]@{}
                        if ($match.Success) {
                            $found = @($sources | Where-Object { $_.sourceId -eq $match.Groups[1].Value })
                            if ($found.Count -gt 0) { $settings = $found[0].settings }
                        }
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = $settings }
                    }
                    'createScene' {
                        $counters.Scene++
                        $sceneId = 'scene_mock_' + $counters.Scene
                        $scenes.Add([pscustomobject]@{ id = $sceneId; name = [string]$request.params.args[0]; nodeSourceIds = (New-Object System.Collections.ArrayList) }) | Out-Null
                        $helper = New-MockSceneHelper $scenes[$scenes.Count - 1]
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = $helper }
                    }
                    'createAndAddSource' {
                        $sceneMatch = [regex]::Match([string]$request.params.resource, 'Scene\["([^"]+)"\]')
                        $counters.Source++
                        $sourceId = 'spout_capture_mock_' + $counters.Source
                        $sources.Add([pscustomobject]@{ sourceId = $sourceId; name = [string]$request.params.args[0]; type = 'spout_capture'; settings = $request.params.args[2] }) | Out-Null
                        $counters.Item++
                        $sceneId = if ($sceneMatch.Success) { $sceneMatch.Groups[1].Value } else { '' }
                        $scene = @($scenes | Where-Object { $_.id -eq $sceneId })
                        if ($scene.Count -gt 0) { $scene[0].nodeSourceIds.Add($sourceId) | Out-Null }
                        $item = [ordered]@{
                            _type       = 'HELPER'
                            resourceId  = ('SceneItem["{0}", "item_{1}", "{2}"]' -f $sceneId, $counters.Item, $sourceId)
                            sourceId    = $sourceId
                            sceneItemId = ('item_{0}' -f $counters.Item)
                            name        = [string]$request.params.args[0]
                        }
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = $item }
                    }
                    'addSource' {
                        $sceneMatch = [regex]::Match([string]$request.params.resource, 'Scene\["([^"]+)"\]')
                        $counters.Item++
                        $sceneId = if ($sceneMatch.Success) { $sceneMatch.Groups[1].Value } else { '' }
                        $sourceId = [string]$request.params.args[0]
                        $scene = @($scenes | Where-Object { $_.id -eq $sceneId })
                        if ($scene.Count -gt 0 -and -not $scene[0].nodeSourceIds.Contains($sourceId)) { $scene[0].nodeSourceIds.Add($sourceId) | Out-Null }
                        $item = [ordered]@{
                            _type       = 'HELPER'
                            resourceId  = ('SceneItem["{0}", "item_{1}", "{2}"]' -f $sceneId, $counters.Item, $sourceId)
                            sourceId    = $sourceId
                            sceneItemId = ('item_{0}' -f $counters.Item)
                            name        = 'item'
                        }
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = $item }
                    }
                    default {
                        $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; error = [ordered]@{ code = -32601; message = ('METHOD_NOT_FOUND ' + $method) } }
                    }
                }
            }

            if ($null -ne $subscriptions -and $subscriptions.PSObject.Properties.Match($method).Count -gt 0) {
                $mode = [string]$subscriptions.$method
                $counters.Event++
                $subscriptionId = 'subscription_mock_' + $counters.Event
                if ($null -ne $reply -and $reply.Contains('result')) { $thenEventData = $reply.result }
                $reply = [ordered]@{ jsonrpc = '2.0'; id = $id; result = [ordered]@{ _type = 'SUBSCRIPTION'; resourceId = $subscriptionId; emitter = 'PROMISE' } }
                if ($mode -eq 'event') { $thenEvent = $subscriptionId }
            }

            if ($null -ne $reply) {
                $replyLine = ConvertTo-JsonLine $reply
                Send-RpcLine -Stream $stream -Line $replyLine
                [System.IO.File]::AppendAllText($TranscriptPath, (ConvertTo-JsonLine ([ordered]@{ dir = 'out'; line = $replyLine })) + "`n")
            }
            if ($thenEvent) {
                $eventData = if ($null -eq $thenEventData) { [ordered]@{} } else { $thenEventData }
                $eventLine = ConvertTo-JsonLine ([ordered]@{
                    jsonrpc = '2.0'
                    result  = [ordered]@{ _type = 'EVENT'; emitter = 'PROMISE'; resourceId = $thenEvent; data = $eventData; isRejected = $false }
                })
                Send-RpcLine -Stream $stream -Line $eventLine
                [System.IO.File]::AppendAllText($TranscriptPath, (ConvertTo-JsonLine ([ordered]@{ dir = 'out'; line = $eventLine })) + "`n")
            }
        }
    } catch {
        # A closed pipe is the normal end of a scenario; record it and exit quietly.
        try { [System.IO.File]::AppendAllText($TranscriptPath, (ConvertTo-JsonLine ([ordered]@{ dir = 'error'; line = $_.Exception.Message })) + "`n") } catch { }
    } finally {
        if ($null -ne $stream) { try { $stream.Dispose() } catch { } }
        if ($null -ne $tcpClient) { try { $tcpClient.Close() } catch { } }
        if ($null -ne $listener) { try { $listener.Stop() } catch { } }
    }
    return 0
}

# ---------------------------------------------------------------------------------------------
# Self test
# ---------------------------------------------------------------------------------------------

$script:SelfTestRequests = New-Object System.Collections.ArrayList

function Assert-SelfTest {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw [HelperError]::new('SelfTest', $Message) }
}

function Assert-ExitCode {
    param($State, [int]$Expected)
    Assert-SelfTest ($State.ExitCode -eq $Expected) ("exit code $($State.ExitCode), expected $Expected; errors: " + (@($State.Errors) -join ' | '))
}

function Assert-UsageError {
    param([scriptblock]$Action, [string]$Label)
    $threw = $false
    $kind = ''
    try { & $Action | Out-Null } catch [HelperError] { $threw = $true; $kind = $_.Exception.Kind }
    Assert-SelfTest $threw "$Label was accepted; expected a usage error"
    Assert-SelfTest ($kind -eq 'Usage') "$Label failed with kind '$kind', expected Usage"
}

function Assert-Methods {
    param($State, [string[]]$Expected)
    $actual = @($State.Requests | ForEach-Object { $_.Method })
    Assert-SelfTest (($actual -join ',') -eq ($Expected -join ',')) ("sent methods [$($actual -join ',')], expected [$($Expected -join ',')]")
}

function Assert-NoMutation {
    param($State)
    $bad = @($State.Requests | Where-Object { $script:MutationMethods -contains $_.Method })
    Assert-SelfTest ($bad.Count -eq 0) ("dry run sent mutations: " + (@($bad | ForEach-Object { $_.Method }) -join ','))
}

function Assert-Action {
    param($State, [string]$Sender, [string]$Action)
    $match = @($State.Actions | Where-Object { $_.sender -ceq $Sender })
    Assert-SelfTest ($match.Count -eq 1) ("expected exactly one action for '$Sender', got $($match.Count)")
    Assert-SelfTest ($match[0].action -ceq $Action) ("action for '$Sender' is '$($match[0].action)', expected '$Action'")
}

function Assert-PlanHas {
    param($State, [string]$Method)
    $count = @($State.PlannedRequests | Where-Object { $_.Method -eq $Method }).Count
    Assert-SelfTest ($count -gt 0) "planned calls have no $Method"
}

function Get-FreeTcpPort {
    $probe = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, 0)
    $probe.Start()
    $port = ([System.Net.IPEndPoint]$probe.LocalEndpoint).Port
    $probe.Stop()
    return $port
}

function Invoke-SelfTestScenario {
    param($Case)

    $dir = Join-Path ([System.IO.Path]::GetTempPath()) ('spout-put-selftest-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    $casePath = Join-Path $dir 'scenario.json'
    $transcriptPath = Join-Path $dir 'transcript.jsonl'
    $readyPath = Join-Path $dir 'ready'

    $scenarioObject = [pscustomobject]$Case.Scenario
    [System.IO.File]::WriteAllText($casePath, (ConvertTo-Json -InputObject $scenarioObject -Depth 12))
    [System.IO.File]::WriteAllText($transcriptPath, '')

    $pipeName = 'slobs-mock-' + [guid]::NewGuid().ToString('N')
    $port = 0
    $transportArgs = @('-MockServer', '-Pipe', $pipeName)
    if ($Case.Transport -eq 'tcp') {
        $port = Get-FreeTcpPort
        $transportArgs = @('-MockServer', '-TcpPort', ([string]$port))
    }

    $exe = (Get-Process -Id $PID).Path
    $argumentList = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"')
    ) + $transportArgs + @(
        '-Scenario', ('"' + $casePath + '"'),
        '-Transcript', ('"' + $transcriptPath + '"'),
        '-ReadyFile', ('"' + $readyPath + '"')
    )
    $child = Start-Process -FilePath $exe -ArgumentList $argumentList -PassThru -WindowStyle Hidden

    try {
        $readyDeadline = [DateTime]::UtcNow.AddSeconds(10)
        while (-not (Test-Path -LiteralPath $readyPath)) {
            if ([DateTime]::UtcNow -gt $readyDeadline) { throw [HelperError]::new('SelfTest', 'mock server did not become ready') }
            Start-Sleep -Milliseconds 25
        }

        $options = [ordered]@{
            Apply            = [bool]$Case.Apply
            Json             = $false
            Reuse            = [bool]$Case.Reuse
            Help             = $false
            SelfTest         = $false
            Senders          = @($Case.Senders)
            Scene            = $(if ($Case.Scene) { [string]$Case.Scene } else { 'Spout Put' })
            Pipe             = $pipeName
            Tcp              = $(if ($Case.Transport -eq 'tcp') { "127.0.0.1:$port" } else { '' })
            TcpEndpoint      = $(if ($Case.Transport -eq 'tcp') { Resolve-TcpEndpoint "127.0.0.1:$port" } else { $null })
            TimeoutMs        = $(if ($Case.TimeoutMs) { [int]$Case.TimeoutMs } else { 4000 })
            ConnectTimeoutMs = 1500
        }
        $logLines = New-Object System.Collections.ArrayList
        $log = { param($Level, $Message) [void]$logLines.Add(('{0}|{1}' -f $Level, $Message)) }.GetNewClosure()

        $state = Invoke-HelperCore -Options $options -Log $log
        if ($null -ne $state.Requests) { foreach ($request in $state.Requests) { [void]$script:SelfTestRequests.Add($request) } }

        & $Case.Check $state $logLines $transcriptPath
    } finally {
        if (-not $child.HasExited) {
            if (-not $child.WaitForExit(1500)) { try { Stop-Process -Id $child.Id -Force } catch { } }
        }
        try { Remove-Item -LiteralPath $dir -Recurse -Force } catch { }
    }
}

function Invoke-SelfTest {
    $cases = New-Object System.Collections.ArrayList

    # 1. Dry run with the scene and sender already present: nothing may be sent that mutates.
    $cases.Add(@{
        Name    = 'dry-run existing sender'
        Senders = @('alpha')
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @('spout_capture_1') })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'Spout Put alpha'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha' } })
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-NoMutation $state
            Assert-Methods $state @('getAvailableSourcesTypesList', 'getScenes', 'getSources', 'getSettings')
            Assert-Action $state 'alpha' 'skip'
            Assert-SelfTest (@($state.PlannedRequests).Count -eq 0) 'dry run planned calls for nothing'
            Assert-SelfTest ((Get-Content -LiteralPath $transcript -Raw) -match '"dir":"in"') 'mock transcript has no requests'
            $json = (Write-StateAsJson $state) | ConvertFrom-Json
            $keys = (($json.PSObject.Properties.Name | Sort-Object) -join ',')
            Assert-SelfTest ($keys -eq 'actions,errors,mode,scene') "json keys [$keys]; expected the plan shape {mode, scene, actions, errors}"
            Assert-SelfTest (@($json.actions).Count -eq 1) 'json actions did not carry the skip'
            Assert-SelfTest ($json.actions[0].sender -eq 'alpha' -and $json.actions[0].action -eq 'skip') 'json action mismatch'
            Assert-SelfTest ((@($log) -join ' ') -match 'already captured in this scene') 'skip reason was not printed'
        }
    }) | Out-Null

    # 2. Dry run with a missing scene: plan must show createScene + createAndAddSource, send none.
    $cases.Add(@{
        Name    = 'dry-run missing scene'
        Senders = @('alpha')
        Scenario = @{ scenes = @(); sources = @() }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-NoMutation $state
            Assert-PlanHas $state 'createScene'
            Assert-PlanHas $state 'createAndAddSource'
            $planned = @($state.PlannedRequests | Where-Object { $_.Method -eq 'createAndAddSource' })
            Assert-SelfTest ($planned[0].Line -match '"spout_capture"') 'planned createAndAddSource lacks the source kind'
            Assert-SelfTest ($planned[0].Line -match '"compositemode":3') 'planned createAndAddSource lacks compositemode 3'
        }
    }) | Out-Null

    # 3. Apply into a missing scene with two senders: exact order and settings.
    $cases.Add(@{
        Name    = 'apply missing scene two senders'
        Senders = @('alpha', 'beta')
        Apply   = $true
        Scenario = @{ scenes = @(); sources = @() }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Methods $state @('getAvailableSourcesTypesList', 'getScenes', 'getSources', 'createScene', 'createAndAddSource', 'createAndAddSource', 'getScenes', 'getSettings', 'getSettings')
            Assert-Action $state 'alpha' 'created'
            Assert-Action $state 'beta' 'created'
            $creates = @($state.Requests | Where-Object { $_.Method -eq 'createAndAddSource' })
            Assert-SelfTest ($creates.Count -eq 2) "expected two createAndAddSource calls, got $($creates.Count)"
            $expected = '["Spout Put alpha","spout_capture",{"spoutsenders":"alpha","compositemode":3}]'
            $actual = ConvertTo-JsonLine @($creates[0].Args | ForEach-Object { $_ })
            Assert-SelfTest ($actual -eq $expected) "createAndAddSource args [$actual]"
            Assert-SelfTest ([string]$creates[0].Resource -match '^Scene\[".+"\]$') "createAndAddSource resource was not the created scene resourceId: $($creates[0].Resource)"
            Assert-SelfTest ($state.SceneAction -eq 'created') "scene action $($state.SceneAction)"
            # The apply path must print each exact call before sending it.
            $mutations = @($state.Requests | Where-Object { $_.Context -eq 'mutate' })
            $printed = @($log | Where-Object { $_ -like 'plan|*' } | ForEach-Object { $_.Substring(5) })
            Assert-SelfTest ($mutations.Count -eq 3) "expected 3 mutations, got $($mutations.Count)"
            Assert-SelfTest ($printed.Count -eq $mutations.Count) "printed $($printed.Count) calls for $($mutations.Count) mutations"
            for ($i = 0; $i -lt $mutations.Count; $i++) {
                Assert-SelfTest ($printed[$i] -eq $mutations[$i].Line) "printed call $i is not the exact line sent: [$($printed[$i])]"
            }
            Assert-SelfTest ($printed[0] -match '"method":"createScene"') 'first printed call was not createScene'
        }
    }) | Out-Null

    # 4. Apply with one sender already in the scene and one missing: skip + create.
    $cases.Add(@{
        Name    = 'apply skip existing create new'
        Senders = @('alpha', 'beta')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @('spout_capture_1') })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'existing'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha' } })
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'skip'
            Assert-Action $state 'beta' 'created'
            $methods = @($state.Requests | ForEach-Object { $_.Method })
            Assert-SelfTest (@($methods | Where-Object { $_ -eq 'createScene' }).Count -eq 0) 'created a scene that already existed'
            Assert-SelfTest (@($methods | Where-Object { $_ -eq 'createAndAddSource' }).Count -eq 1) 'expected exactly one createAndAddSource'
            Assert-SelfTest ((@($log) -join ' ') -match 'now carries 2 requested') 'existing skip or created source was not counted'
        }
    }) | Out-Null

    # 5. Sender captured in another scene: default creates a second source, -Reuse adds the old one.
    $otherScene = @{
        scenes  = @(
            @{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() },
            @{ id = 'scene_2'; name = 'Other'; nodeSourceIds = @('spout_capture_9') }
        )
        sources = @(@{ sourceId = 'spout_capture_9'; name = 'elsewhere'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha' } })
    }
    $cases.Add(@{
        Name     = 'sender in another scene creates'
        Senders  = @('alpha')
        Apply    = $true
        Scenario = $otherScene
        Check    = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Methods $state @('getAvailableSourcesTypesList', 'getScenes', 'getSources', 'getSettings', 'createAndAddSource', 'getScenes', 'getSettings')
            Assert-Action $state 'alpha' 'created'
            Assert-SelfTest (@($state.Warnings).Count -ge 1) 'no warning about the other-scene source'
        }
    }) | Out-Null
    $cases.Add(@{
        Name     = 'sender in another scene reused'
        Senders  = @('alpha')
        Apply    = $true
        Reuse    = $true
        Scenario = $otherScene
        Check    = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'reused'
            $methods = @($state.Requests | ForEach-Object { $_.Method })
            Assert-SelfTest (@($methods | Where-Object { $_ -eq 'createAndAddSource' }).Count -eq 0) 'reuse created a new source'
            Assert-SelfTest (@($methods | Where-Object { $_ -eq 'addSource' }).Count -eq 1) 'reuse did not add the existing source'
        }
    }) | Out-Null

    # 6. Existing source stored with compositemode 1: report only, never update it.
    $cases.Add(@{
        Name    = 'stored mode 1 is reported not fixed'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @('spout_capture_1') })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'old'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha'; compositemode = 1 } })
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'skip'
            $forbidden = @($state.Requests | Where-Object { $script:ForbiddenMethods -contains $_.Method })
            Assert-SelfTest ($forbidden.Count -eq 0) 'sent a forbidden method'
            Assert-SelfTest ((@($state.Warnings) -join ' ') -match 'compositemode 1') 'stored mode 1 was not reported'
        }
    }) | Out-Null

    # 7. Older build: createAndAddSource is unknown -> exit 3, no retry loop.
    $cases.Add(@{
        Name    = 'method not found on create'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() })
            sources = @()
            errors  = @{ createAndAddSource = @{ code = -32601; message = 'METHOD_NOT_FOUND createAndAddSource' } }
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 3
            $creates = @($state.Requests | Where-Object { $_.Method -eq 'createAndAddSource' })
            Assert-SelfTest ($creates.Count -eq 1) "expected one attempt, got $($creates.Count)"
        }
    }) | Out-Null

    # 8. Server rejects createScene as invalid params -> exit 5 with the server text surfaced.
    $cases.Add(@{
        Name    = 'invalid params on createScene'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @()
            sources = @()
            errors  = @{ createScene = @{ code = -32602; message = 'INVALID_PARAMS  sceneName is required;' } }
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 5
            Assert-SelfTest ((@($state.Errors) -join ' ') -match 'INVALID_PARAMS') 'server message was not surfaced'
        }
    }) | Out-Null

    # 9. Busy twice then success: the retry must reuse the same operation, not duplicate work.
    $cases.Add(@{
        Name    = 'busy retried'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @()
            sources = @()
            busy    = @{ createScene = 2 }
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            $scenes = @($state.Requests | Where-Object { $_.Method -eq 'createScene' })
            Assert-SelfTest ($scenes.Count -eq 3) "expected 3 createScene attempts, got $($scenes.Count)"
            Assert-SelfTest (@($state.Requests | Where-Object { $_.Method -eq 'createAndAddSource' }).Count -eq 1) 'expected one createAndAddSource'
        }
    }) | Out-Null

    # 10. Async promise subscription that completes: treated as success.
    $cases.Add(@{
        Name    = 'subscription with event'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() })
            sources = @()
            subscription = @{ createAndAddSource = 'event' }
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'created'
        }
    }) | Out-Null

    # 11. Async promise subscription that never completes -> exit 3, no second create.
    $cases.Add(@{
        Name      = 'subscription without event'
        Senders   = @('alpha')
        Apply     = $true
        TimeoutMs = 700
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() })
            sources = @()
            subscription = @{ createAndAddSource = 'none' }
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 3
            Assert-SelfTest (@($state.Requests | Where-Object { $_.Method -eq 'createAndAddSource' }).Count -eq 1) 'retried an async create'
        }
    }) | Out-Null

    # 12. Nothing listening: exit 2.
    $cases.Add(@{
        Name             = 'no pipe'
        Senders          = @('alpha')
        NoMock           = $true
        ConnectTimeoutMs = 300
        Scenario         = @{ scenes = @(); sources = @() }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 2
            Assert-SelfTest ((@($state.Errors) -join ' ') -match 'Streamlabs') 'connection error did not name Streamlabs'
        }
    }) | Out-Null

    # 13. Build without the Spout2 Capture plugin -> exit 3 after the type probe.
    $cases.Add(@{
        Name    = 'spout type missing'
        Senders = @('alpha')
        Scenario = @{ scenes = @(); sources = @(); omitSpoutType = $true }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 3
            Assert-Methods $state @('getAvailableSourcesTypesList')
        }
    }) | Out-Null

    # 14. Duplicate scene names -> exit 4 before anything is written.
    $cases.Add(@{
        Name    = 'duplicate scene names'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(
                @{ id = 'scene_a'; name = 'Spout Put'; nodeSourceIds = @() },
                @{ id = 'scene_b'; name = 'Spout Put'; nodeSourceIds = @() }
            )
            sources = @()
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 4
            Assert-NoMutation $state
        }
    }) | Out-Null

    # 15. Unsolicited events interleaved with replies must be ignored.
    $cases.Add(@{
        Name    = 'interleaved event ignored'
        Senders = @('alpha')
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @('spout_capture_1') })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'x'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha' } })
            injectEvent = $true
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'skip'
        }
    }) | Out-Null

    # 16. Server closes during a mutation -> exit 5, no blind retry.
    $cases.Add(@{
        Name    = 'socket close mid mutation'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() })
            sources = @()
            closeOn = @('createAndAddSource')
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 5
            Assert-SelfTest (@($state.Requests | Where-Object { $_.Method -eq 'createAndAddSource' }).Count -eq 1) 'closed mutation was retried'
        }
    }) | Out-Null

    # 17. TCP transport: same plan over 127.0.0.1, still read-only.
    $cases.Add(@{
        Name      = 'tcp transport dry run'
        Senders   = @('alpha')
        Transport = 'tcp'
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @('spout_capture_1') })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'x'; type = 'spout_capture'; settings = @{ spoutsenders = 'alpha' } })
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-NoMutation $state
            Assert-Action $state 'alpha' 'skip'
        }
    }) | Out-Null

    # 18. Repeated identical senders collapse; names differing only by case stay distinct.
    $cases.Add(@{
        Name    = 'duplicate senders deduped'
        Senders = @('alpha', 'alpha', 'ALPHA')
        Scenario = @{ scenes = @(); sources = @() }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-SelfTest (@($state.Actions).Count -eq 2) "expected two actions, got $(@($state.Actions).Count)"
            Assert-Action $state 'alpha' 'create'
            Assert-Action $state 'ALPHA' 'create'
            Assert-SelfTest (@($state.PlannedRequests | Where-Object { $_.Method -eq 'createAndAddSource' }).Count -eq 2) 'planned duplicate sources'
        }
    }) | Out-Null

    # 19. A scene name that differs only by case is ambiguous, never a new near-duplicate scene.
    $cases.Add(@{
        Name    = 'scene name differs only by case'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_lower'; name = 'spout put'; nodeSourceIds = @() })
            sources = @()
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 4
            Assert-NoMutation $state
            Assert-SelfTest ((@($state.Errors) -join ' ') -match 'differs in case') 'case conflict was not named'
        }
    }) | Out-Null

    # 20. A malformed reply line is a failed call (exit 5), never an unsupported build (exit 3).
    $cases.Add(@{
        Name    = 'malformed reply'
        Senders = @('alpha')
        Scenario = @{ scenes = @(); sources = @(); malformedOn = @('getScenes') }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 5
            Assert-SelfTest ((@($state.Errors) -join ' ') -match 'not JSON') 'malformed reply was not named'
        }
    }) | Out-Null

    # 21. The planned source name is taken by a source not pinned to this sender: skip, warn,
    #     never create a duplicate display name and never rewrite the existing source.
    $cases.Add(@{
        Name    = 'source name collision'
        Senders = @('alpha')
        Apply   = $true
        Scenario = @{
            scenes  = @(@{ id = 'scene_1'; name = 'Spout Put'; nodeSourceIds = @() })
            sources = @(@{ sourceId = 'spout_capture_1'; name = 'Spout Put alpha'; type = 'spout_capture'; settings = @{ spoutsenders = 'beta' } })
        }
        Check = {
            param($state, $log, $transcript)
            Assert-ExitCode $state 0
            Assert-Action $state 'alpha' 'skip'
            Assert-NoMutation $state
            Assert-SelfTest ((@($state.Warnings) -join ' ') -match 'already exists') 'name collision was not warned'
            Assert-SelfTest ((@($log) -join ' ') -match 'not pinned to this sender') 'skip reason was not printed'
            Assert-SelfTest ((@($log) -join ' ') -match 'now carries 0 requested') 'skipped name collision was counted as a requested source'
        }
    }) | Out-Null

    $passed = 0
    $failed = New-Object System.Collections.ArrayList
    foreach ($case in $cases) {
        try {
            if ($case.NoMock) {
                $options = [ordered]@{
                    Apply = [bool]$case.Apply; Json = $false; Reuse = [bool]$case.Reuse; Help = $false; SelfTest = $false
                    Senders = @($case.Senders); Scene = 'Spout Put'
                    Pipe = 'slobs-mock-missing-' + [guid]::NewGuid().ToString('N'); Tcp = ''; TcpEndpoint = $null
                    TimeoutMs = 800; ConnectTimeoutMs = [int]$case.ConnectTimeoutMs
                }
                $logLines = New-Object System.Collections.ArrayList
                $log = { param($Level, $Message) [void]$logLines.Add(('{0}|{1}' -f $Level, $Message)) }.GetNewClosure()
                $state = Invoke-HelperCore -Options $options -Log $log
                if ($null -ne $state.Requests) { foreach ($request in $state.Requests) { [void]$script:SelfTestRequests.Add($request) } }
                & $case.Check $state $logLines $null
            } else {
                Invoke-SelfTestScenario -Case $case
            }
            $passed++
            Write-Host ('  PASS  ' + $case.Name)
        } catch {
            $failed.Add($case.Name) | Out-Null
            Write-Host ('  FAIL  ' + $case.Name + ' :: ' + $_.Exception.Message) -ForegroundColor Red
        }
    }

    # Invariants across every request the suite observed.
    $all = @($script:SelfTestRequests)
    try {
        $unknown = @($all | Where-Object { $script:AllowedMethods -notcontains $_.Method })
        Assert-SelfTest ($unknown.Count -eq 0) ('sent methods outside the allow-list: ' + (@($unknown | ForEach-Object { $_.Method }) -join ','))
        $forbidden = @($all | Where-Object { $script:ForbiddenMethods -contains $_.Method })
        Assert-SelfTest ($forbidden.Count -eq 0) 'sent a forbidden method (updateSettings/remove/auth/...)'
        foreach ($request in $all) {
            Assert-SelfTest ($request.Line -notmatch "[`r`n]") 'a request line contains a newline'
            Assert-SelfTest ($request.Method -ne 'auth') 'the helper attempted auth'
            Assert-SelfTest ($request.Id -ge 1) 'request id must be >= 1'
            Assert-SelfTest ([string]::IsNullOrWhiteSpace([string]$request.Resource) -eq $false) 'a request has no resource'
        }
        $framing = @($all | Where-Object { $_.Line -notlike '{"jsonrpc":"2.0","id":*' })
        Assert-SelfTest ($framing.Count -eq 0) 'a request line is not a compact jsonrpc object'
        foreach ($request in $all) {
            $parsed = $request.Line | ConvertFrom-Json
            Assert-SelfTest ([string]$parsed.jsonrpc -eq '2.0') 'a request is not jsonrpc 2.0'
            Assert-SelfTest ([string]$parsed.method -eq [string]$request.Method) 'a request line does not carry its method'
            Assert-SelfTest ([string]$parsed.id -eq [string]$request.Id) 'a request line does not carry its id'
            Assert-SelfTest ($request.Line -notmatch 'SceneCollections|allowRemote|wss?://|client_secret') 'a request line mentions a forbidden surface'
        }
        Write-Host ('  PASS  invariants (' + $all.Count + ' requests checked)')
        $passed++
    } catch {
        $failed.Add('invariants') | Out-Null
        Write-Host ('  FAIL  invariants :: ' + $_.Exception.Message) -ForegroundColor Red
    }

    # Argument rules: one separator rule (comma), empty entries rejected, -Tcp loopback only.
    try {
        $two = @(Split-SenderList -Tokens @('alpha,beta'))
        Assert-SelfTest ($two.Count -eq 2) "comma list gave $($two.Count) names"
        $spaced = @(Split-SenderList -Tokens @('stream one,stream two'))
        Assert-SelfTest ($spaced.Count -eq 2) "names containing spaces split into $($spaced.Count) entries"
        Assert-SelfTest ($spaced[0] -ceq 'stream one' -and $spaced[1] -ceq 'stream two') 'spaces inside a sender name were not preserved exactly'
        foreach ($bad in @('alpha,,beta', 'alpha, ,beta', 'alpha,', ',alpha', ' , ')) {
            Assert-UsageError -Action ({ Split-SenderList -Tokens @($bad) }.GetNewClosure()) -Label "-Senders '$bad'"
        }
        foreach ($badName in @('usefirstavailablesender', 'UseFirstAvailableSender', ('bad' + [char]10 + 'name'), ('x' * 256))) {
            Assert-UsageError -Action ({ Split-SenderList -Tokens @($badName) }.GetNewClosure()) -Label "-Senders '$badName'"
        }
        Assert-SelfTest ((Convert-KindToExitCode 'Malformed') -eq 5) 'Malformed did not map to exit 5'
        Assert-SelfTest ((Convert-KindToExitCode 'Rejected') -eq 5) 'Rejected did not map to exit 5'
        $endpoint = Resolve-TcpEndpoint '127.0.0.1:28194'
        Assert-SelfTest ($endpoint.Port -eq 28194) 'loopback endpoint port was not parsed'
        Assert-SelfTest ((Resolve-TcpEndpoint 'localhost:28194').Host -eq 'localhost') 'localhost was not accepted'
        Assert-SelfTest ((Resolve-TcpEndpoint '[::1]:28194').Host -eq '::1') '[::1] was not accepted'
        Assert-SelfTest ((Resolve-TcpEndpoint '28194').Host -eq '127.0.0.1') 'a bare port did not default to loopback'
        foreach ($badTcp in @('192.168.1.10:28194', 'example.com:28194', '0.0.0.0:28194', '[::]:28194')) {
            Assert-UsageError -Action ({ Resolve-TcpEndpoint $badTcp }.GetNewClosure()) -Label "-Tcp '$badTcp'"
        }
        Assert-SelfTest ((Convert-KindToExitCode 'Usage') -eq 64) 'Usage did not map to exit 64'
        Write-Host '  PASS  argument rules (comma separator, empty token, loopback only)'
        $passed++
    } catch {
        $failed.Add('argument rules') | Out-Null
        Write-Host ('  FAIL  argument rules :: ' + $_.Exception.Message) -ForegroundColor Red
    }

    # End-to-end CLI rejections: the process exits 64 before any connection attempt.
    try {
        $cliExe = (Get-Process -Id $PID).Path
        & $cliExe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -Senders 'alpha,,beta' -Pipe 'slobs-mock-missing-args' 2>&1 | Out-Null
        Assert-SelfTest ($LASTEXITCODE -eq 64) "empty sender token exit code was $LASTEXITCODE, expected 64"
        & $cliExe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -Senders 'alpha' -Tcp '192.168.1.10:28194' 2>&1 | Out-Null
        Assert-SelfTest ($LASTEXITCODE -eq 64) "non-loopback -Tcp exit code was $LASTEXITCODE, expected 64"
        & $cliExe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -Pipe 'slobs-mock-missing-args' 2>&1 | Out-Null
        Assert-SelfTest ($LASTEXITCODE -eq 64) "missing -Senders exit code was $LASTEXITCODE, expected 64"
        & $cliExe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -Senders 'usefirstavailablesender' -Pipe 'slobs-mock-missing-args' 2>&1 | Out-Null
        Assert-SelfTest ($LASTEXITCODE -eq 64) "fallback-sentinel sender exit code was $LASTEXITCODE, expected 64"
        Write-Host '  PASS  cli rejections (empty sender token, missing -Senders, fallback sentinel, non-loopback -Tcp)'
        $passed++
    } catch {
        $failed.Add('cli rejections') | Out-Null
        Write-Host ('  FAIL  cli rejections :: ' + $_.Exception.Message) -ForegroundColor Red
    }

    $total = $cases.Count + 3
    Write-Host ''
    if ($failed.Count -eq 0) {
        Write-Host ("SelfTest: {0}/{1} passed" -f $passed, $total) -ForegroundColor Green
        return 0
    }
    Write-Host ("SelfTest: {0}/{1} passed; failed: {2}" -f $passed, $total, ($failed -join ', ')) -ForegroundColor Red
    return 1
}

# ---------------------------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------------------------

if ($MockServer) {
    $scenarioObject = $null
    if (-not [string]::IsNullOrWhiteSpace($Scenario)) {
        $scenarioObject = Get-Content -LiteralPath $Scenario -Raw | ConvertFrom-Json
    }
    exit (Invoke-MockServer -PipeName $Pipe -Port $TcpPort -ScenarioObject $scenarioObject -TranscriptPath $Transcript -ReadyPath $ReadyFile)
}

$resolved = $null
try {
    $resolved = Resolve-Options
} catch [HelperError] {
    Write-Host ('error: ' + $_.Exception.Message) -ForegroundColor Red
    Show-Usage
    exit 64
}

if ($resolved.Help) {
    Show-Usage
    exit 0
}

if ($resolved.SelfTest) {
    exit (Invoke-SelfTest)
}

if ($null -eq $resolved.Senders -or @($resolved.Senders).Count -eq 0) {
    Write-Host 'error: -Senders is required (comma-separated exact Spout sender names).' -ForegroundColor Red
    Show-Usage
    exit 64
}

$consoleLog = New-ConsoleLog
if ($resolved.Json) { $consoleLog = { param($Level, $Message) } }
$finalState = Invoke-HelperCore -Options $resolved -Log $consoleLog
if ($resolved.Json) {
    Write-StateAsJson $finalState
}
exit $finalState.ExitCode
