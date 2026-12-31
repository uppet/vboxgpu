# VirtualBox 7 Qt GUI. Only touch the selected VM's runtime menu, never global settings.
param(
    [Parameter(Mandatory)][string]$Vm,
    [ValidateSet('Inspect','Disable','Restore')][string]$Action = 'Inspect',
    [string]$Owner
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
$windows = @(Get-Process -Name VirtualBoxVM -ErrorAction SilentlyContinue | Where-Object {
    $_.MainWindowHandle -and $_.MainWindowTitle.StartsWith("$Vm [", [StringComparison]::OrdinalIgnoreCase)
})
if ($windows.Count -ne 1) { throw 'No unique VirtualBox GUI for this VM.' }
$window = $windows[0]
$identity = "$($window.Id)-$($window.MainWindowHandle)"
if ($Action -eq 'Restore' -and $Owner -ne $identity) { throw 'The VirtualBox window changed.' }

function Get-UiChild($Parent, $Class) {
    $condition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ClassNameProperty, $Class)
    $item = $Parent.FindFirst([System.Windows.Automation.TreeScope]::Children, $condition)
    if (!$item) { throw "Missing VirtualBox UI element $Class." }
    return $item
}

$root = [System.Windows.Automation.AutomationElement]::FromHandle($window.MainWindowHandle)
$bar = Get-UiChild $root 'UIMenuBar'
$inputMenu = Get-UiChild $bar 'UIActionMenuRuntimeInput'
$menu = $inputMenu.GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern)
if ($menu.Current.ExpandCollapseState -ne 'Collapsed') { throw 'Input menu already open.' }
try {
    $menu.Expand()
    Start-Sleep -Milliseconds 180
    $popup = Get-UiChild $inputMenu 'UIMenu'
    $item = Get-UiChild $popup 'UIActionToggleRuntimeMouseIntegration'
    $toggle = $item.GetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern)
    $before = [string]$toggle.Current.ToggleState
    if ($before -notin 'On','Off') { throw 'Unknown mouse integration state.' }
    $target = switch ($Action) {
        'Disable' { 'Off' }
        'Restore' { 'On' }
        default { $before }
    }
    if ($before -ne $target) {
        if (!$item.Current.IsEnabled) { throw 'Mouse integration cannot be toggled.' }
        $item.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
        Start-Sleep -Milliseconds 200
        if ([string]$toggle.Current.ToggleState -ne $target) { throw 'Mouse integration did not change.' }
    }
    Write-Output "$identity $before $target"
} finally {
    if ($menu.Current.ExpandCollapseState -ne 'Collapsed') { $menu.Collapse() }
}
