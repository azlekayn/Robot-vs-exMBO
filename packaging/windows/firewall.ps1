#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Add, remove or inspect the private-network firewall rules for Robot vs exMBO.
.DESCRIPTION
  This script never runs from the launcher and never elevates itself. An administrator runs it
  explicitly after the user consents. It opens only the P2P, server and discovery ports on the
  Private profile and LocalSubnet; it never disables the firewall and never opens Public/Domain.
.EXAMPLE
  .\firewall.ps1 -Action Add
  .\firewall.ps1 -Action Status
  .\firewall.ps1 -Action Remove
#>
param(
    [ValidateSet('Add','Remove','Status')]
    [string]$Action = 'Status',
    [string]$ClientExe = (Join-Path $PSScriptRoot 'bin\exmbo.exe'),
    [string]$ServerExe = (Join-Path $PSScriptRoot 'bin\gvnet-server.exe')
)

$ErrorActionPreference = 'Stop'
$prefix = 'Robot vs exMBO'
# Rules written before the rename. Add removes them so an upgraded install has no duplicates;
# Remove deletes them so an old install still cleans up completely.
$legacyPrefix = 'SanctuaryPort'

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}
if (-not (Test-Admin)) {
    throw 'Run this script from an Administrator PowerShell. The launcher does not elevate it for you.'
}

$templates = @(
    @{ Kind = 'Client-P2P'; Program = $ClientExe; Protocol = 'UDP'; Port = '3658' },
    @{ Kind = 'Server-TCP'; Program = $ServerExe; Protocol = 'TCP'; Port = '31333' },
    @{ Kind = 'Server-P2P'; Program = $ServerExe; Protocol = 'UDP'; Port = '31334' },
    @{ Kind = 'Server-Discovery'; Program = $ServerExe; Protocol = 'UDP'; Port = '31337' }
)
$all = @($templates | ForEach-Object {
    @{ Name = "$prefix-$($_.Kind)"; Program = $_.Program; Protocol = $_.Protocol; Port = $_.Port }
})
$legacyNames = @($templates | ForEach-Object { "$legacyPrefix-$($_.Kind)" })

function Remove-LegacyRules {
    foreach ($name in $legacyNames) {
        Remove-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue
    }
}

switch ($Action) {
    'Add' {
        if (-not (Test-Path -LiteralPath $ClientExe)) { throw "Client exe not found: $ClientExe" }
        if (-not (Test-Path -LiteralPath $ServerExe)) { throw "Server exe not found: $ServerExe" }
        Remove-LegacyRules
        foreach ($r in $all) {
            if (Get-NetFirewallRule -DisplayName $r.Name -ErrorAction SilentlyContinue) {
                Remove-NetFirewallRule -DisplayName $r.Name
            }
            New-NetFirewallRule -DisplayName $r.Name -Direction Inbound -Action Allow `
                -Program $r.Program -Protocol $r.Protocol -LocalPort $r.Port `
                -Profile Private -RemoteAddress LocalSubnet | Out-Null
        }
        Write-Host 'Added Private/LocalSubnet rules. Public and Domain remain blocked.'
    }
    'Remove' {
        Remove-LegacyRules
        foreach ($r in $all) {
            Remove-NetFirewallRule -DisplayName $r.Name -ErrorAction SilentlyContinue
        }
        Write-Host 'Removed Robot vs exMBO firewall rules.'
    }
    'Status' {
        foreach ($r in $all) {
            $rule = Get-NetFirewallRule -DisplayName $r.Name -ErrorAction SilentlyContinue
            if ($rule) {
                $app = $rule | Get-NetFirewallApplicationFilter
                $port = $rule | Get-NetFirewallPortFilter
                $addr = $rule | Get-NetFirewallAddressFilter
                [pscustomobject]@{
                    Rule          = $rule.DisplayName
                    Enabled       = $rule.Enabled
                    Profile       = $rule.Profile
                    Direction     = $rule.Direction
                    Action        = $rule.Action
                    Program       = $app.Program
                    Protocol      = $port.Protocol
                    LocalPort     = $port.LocalPort
                    RemoteAddress = ($addr.RemoteAddress -join ',')
                } | Format-List | Out-String | Write-Host
            } else {
                Write-Host "$($r.Name): absent"
            }
        }
        foreach ($name in $legacyNames) {
            if (Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue) {
                Write-Host "$name: legacy rule still present; run -Action Remove and -Action Add."
            }
        }
    }
}
