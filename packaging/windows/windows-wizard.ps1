param([string]$Root = '', [switch]$SelfTest, [string]$ControlSchema = '')
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase, System.Windows.Forms, System.Drawing
# Drawn by the CPU: the window is text and buttons, and on an integrated GPU the game and the
# network share the device with it. Hardware rendering held 30 MB of GPU memory and 45 MB of RAM.
[Windows.Media.RenderOptions]::ProcessRenderMode = [Windows.Interop.RenderMode]::SoftwareOnly
if (-not $Root) { $Root = [IO.Path]::GetDirectoryName($PSCommandPath) }
$script:Root = [IO.Path]::GetFullPath($Root)
$script:Bridge = Join-Path $script:Root 'scripts\windows_wizard.py'
$script:Work = Join-Path $script:Root 'work\windows-wizard'
$script:Busy = $null
$script:StatusJob = $null
$script:TickCount = 0
$script:StatusDue = $false
$script:Ready = $false
$script:Installed = $false
$script:LastProfile = $null
$script:BootPython = ''
$script:KnobUi = @{}
$script:PendingSettings = @{}
$script:LoadingSettings = $false
$script:SettingsReload = $false
$script:SpeedTestDue = $false
$script:PacingDue = $false
$script:ApplyingProfile = $false
$script:SettingsDue = [DateTime]::MaxValue
$script:SettingsStateKey = 'SettingsLoading'

[xml]$xaml = @'
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
 Title="DLSS-NR" Width="780" Height="700" MinWidth="640" MinHeight="480" WindowStartupLocation="CenterScreen"
 FontFamily="Segoe UI" FontSize="13" Background="{DynamicResource Bg}" Foreground="{DynamicResource Text}">
 <Window.Resources>
  <!-- The theme's colours. Set-Theme replaces these brushes; everything below refers to them. -->
  <SolidColorBrush x:Key="Bg" Color="#F3F5F9"/>
  <SolidColorBrush x:Key="Card" Color="#FFFFFF"/>
  <SolidColorBrush x:Key="CardBorder" Color="#E3E8EF"/>
  <SolidColorBrush x:Key="Text" Color="#1A2433"/>
  <SolidColorBrush x:Key="Muted" Color="#5B6B80"/>
  <SolidColorBrush x:Key="Accent" Color="#2563EB"/>
  <SolidColorBrush x:Key="AccentText" Color="#FFFFFF"/>
  <SolidColorBrush x:Key="Field" Color="#FFFFFF"/>
  <SolidColorBrush x:Key="FieldBorder" Color="#CBD5E1"/>
  <SolidColorBrush x:Key="Hover" Color="#EEF2F7"/>
  <SolidColorBrush x:Key="Selected" Color="#E0E9FB"/>
  <SolidColorBrush x:Key="Track" Color="#D5DCE6"/>
  <SolidColorBrush x:Key="Good" Color="#15803D"/>
  <SolidColorBrush x:Key="Bad" Color="#DC2626"/>
  <SolidColorBrush x:Key="Warn" Color="#B45309"/>
  <Style x:Key="CardBox" TargetType="Border">
   <Setter Property="Background" Value="{DynamicResource Card}"/><Setter Property="BorderBrush" Value="{DynamicResource CardBorder}"/>
   <Setter Property="BorderThickness" Value="1"/><Setter Property="CornerRadius" Value="8"/><Setter Property="Padding" Value="14,12"/><Setter Property="Margin" Value="0,0,0,10"/>
  </Style>
  <Style x:Key="Heading" TargetType="TextBlock"><Setter Property="FontSize" Value="15"/><Setter Property="FontWeight" Value="SemiBold"/><Setter Property="Margin" Value="0,0,0,8"/></Style>
  <Style x:Key="Note" TargetType="TextBlock"><Setter Property="Foreground" Value="{DynamicResource Muted}"/><Setter Property="FontSize" Value="12"/><Setter Property="TextWrapping" Value="Wrap"/></Style>
  <Style x:Key="FieldLabel" TargetType="TextBlock"><Setter Property="VerticalAlignment" Value="Center"/><Setter Property="Margin" Value="0,0,8,6"/><Setter Property="TextTrimming" Value="CharacterEllipsis"/></Style>
  <Style TargetType="Button">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="Background" Value="{DynamicResource Field}"/><Setter Property="BorderBrush" Value="{DynamicResource FieldBorder}"/>
   <Setter Property="Padding" Value="12,5"/><Setter Property="Margin" Value="0,0,6,6"/><Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Button">
    <Border x:Name="Bd" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="1" CornerRadius="6" Padding="{TemplateBinding Padding}">
     <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.45"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="Primary" TargetType="Button" BasedOn="{StaticResource {x:Type Button}}">
   <Setter Property="Foreground" Value="{DynamicResource AccentText}"/><Setter Property="Background" Value="{DynamicResource Accent}"/><Setter Property="BorderBrush" Value="{DynamicResource Accent}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Button">
    <Border x:Name="Bd" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="1" CornerRadius="6" Padding="{TemplateBinding Padding}">
     <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Opacity" Value="0.88"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Text}"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.45"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="Icon" TargetType="Button">
   <Setter Property="FontFamily" Value="Segoe Fluent Icons, Segoe MDL2 Assets"/><Setter Property="FontSize" Value="13"/>
   <Setter Property="Foreground" Value="{DynamicResource Muted}"/><Setter Property="Width" Value="28"/><Setter Property="Height" Value="28"/>
   <Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Button">
    <Border x:Name="Bd" Background="Transparent" BorderBrush="Transparent" BorderThickness="1" CornerRadius="6"><ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/><Setter Property="Foreground" Value="{DynamicResource Text}"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.4"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="Link" TargetType="Button">
   <Setter Property="Foreground" Value="{DynamicResource Accent}"/><Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Button">
    <Border x:Name="Bd" Background="Transparent" Padding="4,2" CornerRadius="4" BorderThickness="1" BorderBrush="Transparent"><ContentPresenter VerticalAlignment="Center"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.45"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="TextBox">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="Background" Value="{DynamicResource Field}"/><Setter Property="BorderBrush" Value="{DynamicResource FieldBorder}"/>
   <Setter Property="CaretBrush" Value="{DynamicResource Text}"/><Setter Property="SelectionBrush" Value="{DynamicResource Accent}"/>
   <Setter Property="Padding" Value="6,4"/><Setter Property="VerticalContentAlignment" Value="Center"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="TextBox">
    <Border x:Name="Bd" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="1" CornerRadius="6">
     <ScrollViewer x:Name="PART_ContentHost" Margin="{TemplateBinding Padding}" VerticalAlignment="{TemplateBinding VerticalContentAlignment}"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.5"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="ComboBox">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/><Setter Property="MinHeight" Value="28"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="ComboBox">
    <Grid>
     <ToggleButton Focusable="False" ClickMode="Press" IsChecked="{Binding IsDropDownOpen, Mode=TwoWay, RelativeSource={RelativeSource TemplatedParent}}">
      <ToggleButton.Template><ControlTemplate TargetType="ToggleButton">
       <Border x:Name="Bd" Background="{DynamicResource Field}" BorderBrush="{DynamicResource FieldBorder}" BorderThickness="1" CornerRadius="6">
        <Path HorizontalAlignment="Right" VerticalAlignment="Center" Margin="0,0,10,0" Data="M0,0 L4,4 L8,0" Stroke="{DynamicResource Muted}" StrokeThickness="1.5"/></Border>
       <ControlTemplate.Triggers><Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger></ControlTemplate.Triggers>
      </ControlTemplate></ToggleButton.Template>
     </ToggleButton>
     <Border x:Name="FocusRing" BorderBrush="{DynamicResource Accent}" BorderThickness="1" CornerRadius="6" Visibility="Collapsed" IsHitTestVisible="False"/>
     <ContentPresenter Margin="9,0,26,0" VerticalAlignment="Center" IsHitTestVisible="False" Content="{TemplateBinding SelectionBoxItem}" ContentTemplate="{TemplateBinding SelectionBoxItemTemplate}"/>
     <Popup x:Name="PART_Popup" IsOpen="{TemplateBinding IsDropDownOpen}" Placement="Bottom" AllowsTransparency="True" Focusable="False" PopupAnimation="None">
      <Border Background="{DynamicResource Card}" BorderBrush="{DynamicResource FieldBorder}" BorderThickness="1" CornerRadius="6" Margin="0,2,0,0" Padding="2" MinWidth="{Binding ActualWidth, RelativeSource={RelativeSource TemplatedParent}}">
       <ScrollViewer MaxHeight="260" HorizontalScrollBarVisibility="Disabled" VerticalScrollBarVisibility="Auto"><StackPanel IsItemsHost="True" KeyboardNavigation.DirectionalNavigation="Contained"/></ScrollViewer>
      </Border>
     </Popup>
    </Grid>
    <ControlTemplate.Triggers>
     <Trigger Property="IsKeyboardFocusWithin" Value="True"><Setter TargetName="FocusRing" Property="Visibility" Value="Visible"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.5"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="ComboBoxItem">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="ComboBoxItem">
    <Border x:Name="Bd" Background="Transparent" Padding="8,5" CornerRadius="4"><ContentPresenter/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsSelected" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Selected}"/></Trigger>
     <Trigger Property="IsHighlighted" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="CheckBox">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/><Setter Property="Cursor" Value="Hand"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="CheckBox">
    <StackPanel Orientation="Horizontal" Background="Transparent">
     <Border x:Name="Box" Width="16" Height="16" CornerRadius="4" BorderThickness="1" BorderBrush="{DynamicResource FieldBorder}" Background="{DynamicResource Field}" VerticalAlignment="Center">
      <Path x:Name="Mark" Data="M3,7.5 L6,10.5 L11.5,4" Stroke="{DynamicResource AccentText}" StrokeThickness="2" Visibility="Collapsed"/></Border>
     <ContentPresenter Margin="8,0,0,0" VerticalAlignment="Center"/>
    </StackPanel>
    <ControlTemplate.Triggers>
     <Trigger Property="IsChecked" Value="True"><Setter TargetName="Box" Property="Background" Value="{DynamicResource Accent}"/><Setter TargetName="Box" Property="BorderBrush" Value="{DynamicResource Accent}"/><Setter TargetName="Mark" Property="Visibility" Value="Visible"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Box" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="TrackFill" TargetType="RepeatButton">
   <Setter Property="Focusable" Value="False"/><Setter Property="IsTabStop" Value="False"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="RepeatButton"><Border Background="Transparent"><Border Height="4" CornerRadius="2" Background="{DynamicResource Accent}"/></Border></ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="TrackRest" TargetType="RepeatButton">
   <Setter Property="Focusable" Value="False"/><Setter Property="IsTabStop" Value="False"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="RepeatButton"><Border Background="Transparent"><Border Height="4" CornerRadius="2" Background="{DynamicResource Track}"/></Border></ControlTemplate></Setter.Value></Setter>
  </Style>
  <!-- A slider takes the keyboard when clicked: the arrows move it a step, Page Up/Down five. -->
  <Style TargetType="Slider">
   <Setter Property="Focusable" Value="True"/><Setter Property="IsMoveToPointEnabled" Value="True"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/><Setter Property="Cursor" Value="Hand"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Slider">
    <Grid Height="24" Background="Transparent"><Track x:Name="PART_Track">
     <Track.DecreaseRepeatButton><RepeatButton Style="{StaticResource TrackFill}" Command="{x:Static Slider.DecreaseLarge}"/></Track.DecreaseRepeatButton>
     <Track.IncreaseRepeatButton><RepeatButton Style="{StaticResource TrackRest}" Command="{x:Static Slider.IncreaseLarge}"/></Track.IncreaseRepeatButton>
     <Track.Thumb><Thumb Focusable="False"><Thumb.Template><ControlTemplate TargetType="Thumb">
      <Grid Width="20" Height="20" Background="Transparent">
       <Ellipse x:Name="Ring" Fill="{DynamicResource Accent}" Opacity="0"/>
       <Ellipse Width="14" Height="14" Fill="{DynamicResource Card}" Stroke="{DynamicResource Accent}" StrokeThickness="2"/>
      </Grid>
      <ControlTemplate.Triggers>
       <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Ring" Property="Opacity" Value="0.2"/></Trigger>
       <DataTrigger Binding="{Binding IsKeyboardFocused, RelativeSource={RelativeSource AncestorType=Slider}}" Value="True"><Setter TargetName="Ring" Property="Opacity" Value="0.35"/></DataTrigger>
      </ControlTemplate.Triggers>
     </ControlTemplate></Thumb.Template></Thumb></Track.Thumb>
    </Track></Grid>
    <ControlTemplate.Triggers><Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.45"/></Trigger></ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="TabControl">
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="TabControl">
    <DockPanel><TabPanel DockPanel.Dock="Top" IsItemsHost="True" Margin="0,0,0,10"/><ContentPresenter x:Name="PART_SelectedContentHost" ContentSource="SelectedContent"/></DockPanel>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="TabItem">
   <Setter Property="Foreground" Value="{DynamicResource Muted}"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/><Setter Property="Cursor" Value="Hand"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="TabItem">
    <Border x:Name="Bd" Padding="12,5" Margin="0,0,4,0" CornerRadius="6" Background="Transparent" BorderThickness="1" BorderBrush="Transparent"><ContentPresenter ContentSource="Header"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
     <Trigger Property="IsSelected" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Card}"/><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource CardBorder}"/><Setter Property="Foreground" Value="{DynamicResource Text}"/></Trigger>
     <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="Expander">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="Expander">
    <DockPanel>
     <ToggleButton DockPanel.Dock="Top" Cursor="Hand" FocusVisualStyle="{x:Null}" Foreground="{TemplateBinding Foreground}" Content="{TemplateBinding Header}" IsChecked="{Binding IsExpanded, Mode=TwoWay, RelativeSource={RelativeSource TemplatedParent}}">
      <ToggleButton.Template><ControlTemplate TargetType="ToggleButton">
       <Border x:Name="Bd" Background="Transparent" Padding="2,3" CornerRadius="4" BorderThickness="1" BorderBrush="Transparent">
        <StackPanel Orientation="Horizontal">
         <Path x:Name="Arrow" Width="8" Height="8" Margin="2,0,8,0" VerticalAlignment="Center" Data="M2,0 L6,4 L2,8" Stroke="{DynamicResource Muted}" StrokeThickness="1.5"/>
         <ContentPresenter VerticalAlignment="Center"/>
        </StackPanel>
       </Border>
       <ControlTemplate.Triggers>
        <Trigger Property="IsChecked" Value="True"><Setter TargetName="Arrow" Property="Data" Value="M0,2 L4,6 L8,2"/></Trigger>
        <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
        <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="Bd" Property="BorderBrush" Value="{DynamicResource Accent}"/></Trigger>
       </ControlTemplate.Triggers>
      </ControlTemplate></ToggleButton.Template>
     </ToggleButton>
     <ContentPresenter x:Name="Body" Visibility="Collapsed" Margin="0,6,0,0"/>
    </DockPanel>
    <ControlTemplate.Triggers><Trigger Property="IsExpanded" Value="True"><Setter TargetName="Body" Property="Visibility" Value="Visible"/></Trigger></ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="ScrollBar">
   <Setter Property="Width" Value="10"/><Setter Property="MinWidth" Value="10"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="ScrollBar">
    <Track x:Name="PART_Track" Orientation="{TemplateBinding Orientation}" IsDirectionReversed="True">
     <Track.Thumb><Thumb><Thumb.Template><ControlTemplate TargetType="Thumb"><Border Background="{DynamicResource Track}" CornerRadius="4" Margin="2"/></ControlTemplate></Thumb.Template></Thumb></Track.Thumb>
    </Track>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style TargetType="ToolTip">
   <Setter Property="Background" Value="{DynamicResource Card}"/><Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="BorderBrush" Value="{DynamicResource FieldBorder}"/><Setter Property="Padding" Value="8,6"/>
   <Setter Property="ContentTemplate"><Setter.Value><DataTemplate><TextBlock Text="{Binding}" TextWrapping="Wrap" MaxWidth="380"/></DataTemplate></Setter.Value></Setter>
  </Style>
  <!-- The game list: two ways of choosing a game, a list of the games found, each with its labels. -->
  <Style x:Key="Segment" TargetType="RadioButton">
   <Setter Property="Foreground" Value="{DynamicResource Muted}"/><Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="RadioButton">
    <Border x:Name="Bd" Background="Transparent" CornerRadius="6" Padding="12,4"><ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Card}"/></Trigger>
     <Trigger Property="IsChecked" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Selected}"/><Setter Property="Foreground" Value="{DynamicResource Accent}"/><Setter Property="FontWeight" Value="SemiBold"/></Trigger>
     <Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.5"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="GameListBox" TargetType="ListBox">
   <Setter Property="Background" Value="{DynamicResource Field}"/><Setter Property="BorderBrush" Value="{DynamicResource FieldBorder}"/>
   <Setter Property="ScrollViewer.HorizontalScrollBarVisibility" Value="Disabled"/><Setter Property="ScrollViewer.CanContentScroll" Value="True"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="ListBox">
    <Border Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="1" CornerRadius="6" Padding="3">
     <ScrollViewer Focusable="False" Padding="0"><ItemsPresenter/></ScrollViewer>
    </Border>
    <ControlTemplate.Triggers><Trigger Property="IsEnabled" Value="False"><Setter Property="Opacity" Value="0.6"/></Trigger></ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <Style x:Key="GameItem" TargetType="ListBoxItem">
   <Setter Property="Foreground" Value="{DynamicResource Text}"/><Setter Property="Cursor" Value="Hand"/><Setter Property="FocusVisualStyle" Value="{x:Null}"/>
   <Setter Property="HorizontalContentAlignment" Value="Stretch"/>
   <Setter Property="Template"><Setter.Value><ControlTemplate TargetType="ListBoxItem">
    <Border x:Name="Bd" Background="Transparent" CornerRadius="6" Padding="8,6" Margin="0,0,0,1"><ContentPresenter/></Border>
    <ControlTemplate.Triggers>
     <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Hover}"/></Trigger>
     <Trigger Property="IsSelected" Value="True"><Setter TargetName="Bd" Property="Background" Value="{DynamicResource Selected}"/></Trigger>
    </ControlTemplate.Triggers>
   </ControlTemplate></Setter.Value></Setter>
  </Style>
  <DataTemplate x:Key="GameRow">
   <Grid ToolTip="{Binding Tip}">
    <Grid.ColumnDefinitions><ColumnDefinition Width="Auto"/><ColumnDefinition Width="*"/><ColumnDefinition Width="Auto"/></Grid.ColumnDefinitions>
    <Border Width="36" Height="36" CornerRadius="7" Background="{DynamicResource Hover}" Margin="0,1,10,0" VerticalAlignment="Top">
     <Grid>
      <TextBlock Text="{Binding Initial}" FontSize="16" FontWeight="SemiBold" Foreground="{DynamicResource Muted}" HorizontalAlignment="Center" VerticalAlignment="Center"/>
      <Image Source="{Binding Icon}" Width="32" Height="32" Stretch="Uniform" RenderOptions.BitmapScalingMode="HighQuality"/>
     </Grid>
    </Border>
    <StackPanel Grid.Column="1">
     <TextBlock Text="{Binding Name}" FontWeight="SemiBold" TextTrimming="CharacterEllipsis"/>
     <ItemsControl ItemsSource="{Binding Badges}" Focusable="False" IsTabStop="False">
      <ItemsControl.ItemsPanel><ItemsPanelTemplate><WrapPanel/></ItemsPanelTemplate></ItemsControl.ItemsPanel>
      <ItemsControl.ItemTemplate><DataTemplate>
       <Border x:Name="Chip" CornerRadius="4" Padding="6,0,6,1" Margin="0,3,4,0" BorderThickness="1" Background="{DynamicResource Hover}" BorderBrush="{DynamicResource CardBorder}" ToolTip="{Binding Tip}">
        <TextBlock x:Name="ChipText" Text="{Binding Text}" FontSize="11" Foreground="{DynamicResource Muted}"/>
       </Border>
       <DataTemplate.Triggers>
        <DataTrigger Binding="{Binding Kind}" Value="way"><Setter TargetName="Chip" Property="Background" Value="{DynamicResource Accent}"/><Setter TargetName="Chip" Property="BorderBrush" Value="{DynamicResource Accent}"/><Setter TargetName="ChipText" Property="Foreground" Value="{DynamicResource AccentText}"/><Setter TargetName="ChipText" Property="FontWeight" Value="SemiBold"/></DataTrigger>
        <DataTrigger Binding="{Binding Kind}" Value="upscaler"><Setter TargetName="Chip" Property="Background" Value="Transparent"/><Setter TargetName="Chip" Property="BorderBrush" Value="{DynamicResource Accent}"/><Setter TargetName="ChipText" Property="Foreground" Value="{DynamicResource Accent}"/></DataTrigger>
        <DataTrigger Binding="{Binding Kind}" Value="good"><Setter TargetName="Chip" Property="Background" Value="Transparent"/><Setter TargetName="Chip" Property="BorderBrush" Value="{DynamicResource Good}"/><Setter TargetName="ChipText" Property="Foreground" Value="{DynamicResource Good}"/></DataTrigger>
        <DataTrigger Binding="{Binding Kind}" Value="warn"><Setter TargetName="Chip" Property="Background" Value="Transparent"/><Setter TargetName="Chip" Property="BorderBrush" Value="{DynamicResource Warn}"/><Setter TargetName="ChipText" Property="Foreground" Value="{DynamicResource Warn}"/></DataTrigger>
       </DataTemplate.Triggers>
      </DataTemplate></ItemsControl.ItemTemplate>
     </ItemsControl>
     <TextBlock x:Name="Note" Text="{Binding Note}" FontSize="12" Foreground="{DynamicResource Muted}" TextWrapping="Wrap" Margin="0,3,0,0"/>
    </StackPanel>
    <TextBlock Grid.Column="2" Text="{Binding SourceText}" FontSize="11" Foreground="{DynamicResource Muted}" Margin="8,1,0,0" VerticalAlignment="Top"/>
   </Grid>
   <DataTemplate.Triggers>
    <DataTrigger Binding="{Binding NoteKind}" Value="bad"><Setter TargetName="Note" Property="Foreground" Value="{DynamicResource Bad}"/></DataTrigger>
   </DataTemplate.Triggers>
  </DataTemplate>
 </Window.Resources>
 <DockPanel Margin="16,12,16,10">
  <DockPanel DockPanel.Dock="Top" Margin="0,0,0,10">
   <StackPanel DockPanel.Dock="Right" Orientation="Horizontal" VerticalAlignment="Center">
    <ComboBox x:Name="Language" Width="110" ToolTip="">
     <ComboBoxItem Content="English" Tag="en"/>
     <ComboBoxItem Content="中文" Tag="zh"/>
     <ComboBoxItem Content="Русский" Tag="ru"/>
     <ComboBoxItem Content="Español" Tag="es"/>
    </ComboBox>
    <Button x:Name="Theme" Style="{StaticResource Icon}" Margin="6,0,0,0" ToolTip=""/>
   </StackPanel>
   <StackPanel Orientation="Horizontal" VerticalAlignment="Center">
    <TextBlock Text="DLSS-NR" FontSize="20" FontWeight="SemiBold" VerticalAlignment="Center"/>
    <TextBlock x:Name="Subtitle" Text="" Foreground="{DynamicResource Muted}" Margin="10,4,0,0" VerticalAlignment="Center"/>
    <Button x:Name="UpdateBanner" Style="{StaticResource Link}" Margin="12,4,0,0" VerticalAlignment="Center" Visibility="Collapsed"/>
   </StackPanel>
  </DockPanel>
  <StackPanel DockPanel.Dock="Bottom" Margin="0,6,0,0">
   <ProgressBar x:Name="Spinner" Height="2" Visibility="Collapsed" IsIndeterminate="False" Foreground="{DynamicResource Accent}" Background="{DynamicResource Track}" BorderThickness="0"/>
   <TextBlock x:Name="Progress" Text="" Foreground="{DynamicResource Muted}" TextWrapping="Wrap" Margin="2,5,0,0"/>
  </StackPanel>
  <TabControl x:Name="Pages">
   <TabItem x:Name="SetupTab" Header="">
    <ScrollViewer x:Name="MainScroll" VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Disabled">
     <StackPanel>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <DockPanel Margin="0,0,0,8">
         <Border DockPanel.Dock="Right" Background="{DynamicResource Hover}" CornerRadius="8" Padding="2" VerticalAlignment="Center">
          <StackPanel Orientation="Horizontal">
           <RadioButton x:Name="LibraryMode" GroupName="GameMode" Style="{StaticResource Segment}" IsChecked="True"/>
           <RadioButton x:Name="ManualMode" GroupName="GameMode" Style="{StaticResource Segment}"/>
          </StackPanel>
         </Border>
         <TextBlock x:Name="GameHeading" Style="{StaticResource Heading}" Margin="0" VerticalAlignment="Center"/>
        </DockPanel>
        <StackPanel x:Name="LibraryPanel">
         <DockPanel Margin="0,0,0,6">
          <Button x:Name="RefreshGames" DockPanel.Dock="Right" Margin="6,0,0,0"/>
          <ComboBox x:Name="GameSource" DockPanel.Dock="Right" Width="170" Margin="6,0,0,0"/>
          <Grid>
           <TextBox x:Name="GameSearch"/>
           <TextBlock x:Name="SearchHint" IsHitTestVisible="False" Foreground="{DynamicResource Muted}" Margin="9,0,0,0" VerticalAlignment="Center"/>
          </Grid>
         </DockPanel>
         <ListBox x:Name="GameList" Style="{StaticResource GameListBox}" ItemContainerStyle="{StaticResource GameItem}" ItemTemplate="{StaticResource GameRow}" Height="300"
                  VirtualizingStackPanel.IsVirtualizing="True" VirtualizingStackPanel.ScrollUnit="Pixel"/>
         <DockPanel Margin="0,6,0,8">
          <CheckBox x:Name="OnlyNr" DockPanel.Dock="Right" Margin="8,0,0,0" VerticalAlignment="Center"/>
          <TextBlock x:Name="LibraryNote" Style="{StaticResource Note}" VerticalAlignment="Center"/>
         </DockPanel>
        </StackPanel>
        <Grid><Grid.ColumnDefinitions><ColumnDefinition Width="140"/><ColumnDefinition Width="*"/><ColumnDefinition Width="Auto"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="GameLabel" Style="{StaticResource FieldLabel}"/><TextBox x:Name="GamePath" Grid.Column="1" Margin="0,0,6,6" ToolTip=""/><Button x:Name="BrowseGame" Grid.Column="2" Margin="0,0,0,6"/>
        </Grid>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="FilesHeading" Style="{StaticResource Heading}"/>
        <Grid><Grid.ColumnDefinitions><ColumnDefinition Width="140"/><ColumnDefinition Width="*"/><ColumnDefinition Width="Auto"/></Grid.ColumnDefinitions>
         <Grid.RowDefinitions><RowDefinition Height="Auto"/><RowDefinition Height="Auto"/></Grid.RowDefinitions>
         <TextBlock x:Name="DllLabel" Style="{StaticResource FieldLabel}"/><TextBox x:Name="DllPath" Grid.Column="1" Margin="0,0,6,0" ToolTip=""/><Button x:Name="BrowseDll" Grid.Column="2" Margin="0,0,0,0"/>
         <TextBlock x:Name="PythonLabel" Grid.Row="1" Style="{StaticResource FieldLabel}" Visibility="Collapsed"/><TextBox x:Name="PythonPath" Grid.Row="1" Grid.Column="1" Margin="0,0,6,6" Visibility="Collapsed"/><Button x:Name="BrowsePython" Grid.Row="1" Grid.Column="2" Margin="0,0,0,6" Visibility="Collapsed"/>
        </Grid>
        <WrapPanel Margin="140,0,0,0" Visibility="Collapsed"><Button x:Name="FindPython" Margin="0,0,6,0"/><Button x:Name="GetPython" Margin="0"/></WrapPanel>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="ConnectHeading" Style="{StaticResource Heading}"/>
        <Grid><Grid.ColumnDefinitions><ColumnDefinition Width="140"/><ColumnDefinition Width="*"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="ApiLabel" Style="{StaticResource FieldLabel}" Margin="0,0,8,0"/><ComboBox x:Name="Api" Grid.Column="1" SelectedIndex="0"><ComboBoxItem x:Name="ApiVulkan" Content=""/><ComboBoxItem x:Name="ApiDxvk" Content=""/><ComboBoxItem x:Name="ApiD3d12" Content=""/></ComboBox>
        </Grid>
        <TextBlock x:Name="ApiNote" Style="{StaticResource Note}" Margin="140,6,0,0" Visibility="Collapsed"/>
        <Expander x:Name="LaunchOptions" Header="" Margin="0,8,0,0">
         <StackPanel Margin="18,2,0,4">
          <TextBlock x:Name="ArgsLabel" Text="" Margin="0,0,0,4"/><TextBox x:Name="GameArgs" ToolTip=""/>
          <CheckBox x:Name="Fossilize" IsChecked="True" Content="" Margin="0,8,0,0" ToolTip=""/>
         </StackPanel>
        </Expander>
        <TextBlock x:Name="FirstTestHint" Style="{StaticResource Note}" Margin="0,8,0,10"/>
        <WrapPanel><Button x:Name="Check"/><Button x:Name="Dependencies" Visibility="Collapsed"/><Button x:Name="Install" Style="{StaticResource Primary}"/><Button x:Name="Uninstall"/></WrapPanel>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="CompareHeading" Style="{StaticResource Heading}"/>
        <WrapPanel><Button x:Name="Launch"/><Button x:Name="Toggle"/><Button x:Name="SpeedTest"/></WrapPanel>
        <TextBlock x:Name="EffectState" Text="" FontWeight="SemiBold" Margin="0,4,0,2"/>
        <TextBlock x:Name="RuntimeState" Text="" Style="{StaticResource Note}" FontSize="13"/>
        <TextBlock x:Name="FpsHint" Style="{StaticResource Note}" Margin="0,6,0,0"/>
        <TextBlock x:Name="SpeedState" Style="{StaticResource Note}" Margin="0,6,0,0"/>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <DockPanel>
        <Button x:Name="Report" DockPanel.Dock="Right" VerticalAlignment="Top" Margin="8,0,0,0"/>
        <Expander x:Name="CheckDetails" Header=""><TextBox x:Name="Details" IsReadOnly="True" TextWrapping="Wrap" AcceptsReturn="True" VerticalScrollBarVisibility="Auto" Height="160" FontFamily="Consolas" FontSize="12" VerticalContentAlignment="Top"/></Expander>
       </DockPanel>
      </Border>
     </StackPanel>
    </ScrollViewer>
   </TabItem>
   <TabItem x:Name="ControlsTab" Header="">
    <ScrollViewer VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Disabled">
     <StackPanel>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <DockPanel>
         <TextBlock x:Name="ControlsEffectState" DockPanel.Dock="Right" FontWeight="SemiBold" VerticalAlignment="Center" Margin="10,0,0,6"/>
         <WrapPanel><Button x:Name="ControlsToggle" Style="{StaticResource Primary}"/><Button x:Name="ControlsLaunch"/></WrapPanel>
        </DockPanel>
        <TextBlock x:Name="ControlsRuntimeState" Style="{StaticResource Note}" FontSize="13"/>
        <TextBlock x:Name="FrameReadout" Style="{StaticResource Note}" Margin="0,2,0,0"/>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <DockPanel Margin="0,0,0,4">
         <Button x:Name="ResetSettings" DockPanel.Dock="Right" Style="{StaticResource Link}"/>
         <TextBlock x:Name="SettingsState" DockPanel.Dock="Right" Style="{StaticResource Note}" VerticalAlignment="Center" Margin="0,0,10,0"/>
         <TextBlock x:Name="ControlsHeading" Style="{StaticResource Heading}" Margin="0" VerticalAlignment="Center"/>
        </DockPanel>
        <StackPanel x:Name="KnobRows"/>
        <Expander x:Name="MoreSettings" Header="" Margin="0,6,0,0"><StackPanel x:Name="MoreKnobRows"/></Expander>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="PacingHeading" Style="{StaticResource Heading}"/>
        <CheckBox x:Name="AsyncMode" Content="" ToolTip=""/>
        <CheckBox x:Name="GpuImagePath" Content="" ToolTip="" Margin="0,8,0,0" IsChecked="True"/>
        <TextBlock x:Name="GpuImageNote" Style="{StaticResource Note}" Margin="0,4,0,0"/>
        <Grid Margin="0,8,0,0"><Grid.ColumnDefinitions><ColumnDefinition Width="170"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="EveryLabel" VerticalAlignment="Center" ToolTip=""/>
         <ComboBox x:Name="EveryFrame" Grid.Column="1" Margin="8,0,0,0" SelectedIndex="0" ToolTip=""><ComboBoxItem x:Name="Every1" Tag="1" Content=""/><ComboBoxItem x:Name="Every2" Tag="2" Content=""/><ComboBoxItem x:Name="Every3" Tag="3" Content=""/><ComboBoxItem x:Name="Every4" Tag="4" Content=""/></ComboBox>
        </Grid>
        <CheckBox x:Name="ChangeMetric" Content="" ToolTip="" Margin="0,8,0,0"/>
        <Grid Margin="0,8,0,0"><Grid.ColumnDefinitions><ColumnDefinition Width="170"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="BackendLabel" VerticalAlignment="Center" ToolTip=""/>
         <ComboBox x:Name="BackendChoice" Grid.Column="1" Margin="8,0,0,0" SelectedIndex="0" ToolTip=""><ComboBoxItem x:Name="BackendVulkan" Tag="vulkan" Content=""/><ComboBoxItem x:Name="BackendOpencl" Tag="opencl" Content=""/><ComboBoxItem x:Name="BackendOpenclFast" Tag="opencl-fast" Content=""/></ComboBox>
        </Grid>
        <CheckBox x:Name="EditCache" Content="" ToolTip="" Margin="0,8,0,0"/>
        <CheckBox x:Name="EditCacheFade" Content="" ToolTip="" Margin="24,4,0,0"/>
        <TextBlock x:Name="EditCacheNote" Style="{StaticResource Note}" Margin="0,4,0,0"/>
        <CheckBox x:Name="Dx12Async" Content="" ToolTip="" Margin="0,8,0,0"/>
        <Grid Margin="24,4,0,0"><Grid.ColumnDefinitions><ColumnDefinition Width="146"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="Dx12AsyncLagLabel" VerticalAlignment="Center" ToolTip=""/>
         <ComboBox x:Name="Dx12AsyncLag" Grid.Column="1" Margin="8,0,0,0" SelectedIndex="1" ToolTip=""><ComboBoxItem x:Name="Dx12AsyncLag1" Tag="1" Content=""/><ComboBoxItem x:Name="Dx12AsyncLag2" Tag="2" Content=""/><ComboBoxItem x:Name="Dx12AsyncLag3" Tag="3" Content=""/><ComboBoxItem x:Name="Dx12AsyncLag4" Tag="4" Content=""/><ComboBoxItem x:Name="Dx12AsyncLag0" Tag="0" Content=""/></ComboBox>
        </Grid>
        <TextBlock x:Name="Dx12AsyncNote" Style="{StaticResource Note}" Margin="0,4,0,0"/>
        <CheckBox x:Name="Dx12Inproc" Content="" ToolTip="" Margin="0,8,0,0" IsChecked="True"/>
        <TextBlock x:Name="PacingNote" Style="{StaticResource Note}" Margin="0,8,0,0"/>
        <Grid Margin="0,10,0,0"><Grid.ColumnDefinitions><ColumnDefinition Width="170"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="CounterLabel" VerticalAlignment="Center" ToolTip=""/>
         <StackPanel Grid.Column="1" Orientation="Horizontal" Margin="8,0,0,0">
          <CheckBox x:Name="CounterCheck" VerticalAlignment="Center" ToolTip=""/>
          <ComboBox x:Name="CounterCorner" Margin="10,0,0,0" Width="110" SelectedIndex="0" ToolTip=""><ComboBoxItem x:Name="CounterTL" Tag="1" Content=""/><ComboBoxItem x:Name="CounterTR" Tag="2" Content=""/><ComboBoxItem x:Name="CounterBL" Tag="3" Content=""/><ComboBoxItem x:Name="CounterBR" Tag="4" Content=""/></ComboBox>
         </StackPanel>
        </Grid>
        <TextBlock x:Name="CounterNote" Style="{StaticResource Note}" Margin="0,4,0,0"/>
<Grid Margin="0,10,0,0"><Grid.ColumnDefinitions><ColumnDefinition Width="170"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
         <TextBlock x:Name="GraphsLabel" VerticalAlignment="Center" ToolTip=""/>
         <CheckBox x:Name="GraphsCheck" Grid.Column="1" Margin="8,0,0,0" IsChecked="True" ToolTip=""/>
        </Grid>
        <TextBlock x:Name="GraphsNote" Style="{StaticResource Note}" Margin="0,4,0,0"/>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="PresetHeading" Style="{StaticResource Heading}"/>
        <ComboBox x:Name="PresetChoice" SelectedIndex="0" ToolTip=""><ComboBoxItem x:Name="PresetA" Tag="A" Content=""/><ComboBoxItem x:Name="PresetB" Tag="B" Content=""/></ComboBox>
        <TextBlock x:Name="PresetNote" Style="{StaticResource Note}" Margin="0,8,0,0"/>
       </StackPanel>
      </Border>
     </StackPanel>
    </ScrollViewer>
   </TabItem>
   <TabItem x:Name="AboutTab" Header="">
    <ScrollViewer VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Disabled">
     <StackPanel>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock Text="DLSS-NR on Intel" FontSize="18" FontWeight="SemiBold"/>
        <TextBlock x:Name="AboutVersion" Style="{StaticResource Note}" FontSize="13" Margin="0,2,0,8"/>
        <TextBlock x:Name="AboutText" TextWrapping="Wrap"/>
        <WrapPanel Margin="0,10,0,0"><Button x:Name="OpenRepository"/><Button x:Name="OpenReleases"/><Button x:Name="OpenIssues"/></WrapPanel>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="UpdatesHeading" Style="{StaticResource Heading}"/>
        <TextBlock x:Name="UpdateState" TextWrapping="Wrap" Margin="0,0,0,8"/>
        <WrapPanel><Button x:Name="CheckUpdates"/><Button x:Name="OpenUpdate" Style="{StaticResource Primary}" Visibility="Collapsed"/></WrapPanel>
        <CheckBox x:Name="UpdateAtStart" Content="" IsChecked="True" Margin="0,8,0,0"/>
        <TextBlock x:Name="UpdateNote" Style="{StaticResource Note}" Margin="0,6,0,0"/>
       </StackPanel>
      </Border>
      <Border Style="{StaticResource CardBox}">
       <StackPanel>
        <TextBlock x:Name="CreditsHeading" Style="{StaticResource Heading}"/>
        <TextBlock x:Name="CreditsText" TextWrapping="Wrap"/>
       </StackPanel>
      </Border>
     </StackPanel>
    </ScrollViewer>
   </TabItem>
  </TabControl>
 </DockPanel>
</Window>
'@
$script:Window = [Windows.Markup.XamlReader]::Load([Xml.XmlNodeReader]::new($xaml))
$script:Ui = @{}
foreach($name in @('DllPath','GamePath','PythonPath','BrowseDll','BrowseGame','BrowsePython','FindPython','GetPython','Api','GameArgs','Fossilize','Check','Dependencies','Install','Uninstall','Launch','Toggle','SpeedTest','EffectState','RuntimeState','Report','Progress','Spinner','Details','CheckDetails','MainScroll','Subtitle','FilesHeading','DllLabel','GameLabel','PythonLabel','ConnectHeading','ApiLabel','ApiVulkan','ApiDxvk','ApiD3d12','LaunchOptions','ArgsLabel','FirstTestHint','CompareHeading','FpsHint','SpeedState','Language','Theme')) {
    $script:Ui[$name] = $script:Window.FindName($name)
    if($null -eq $script:Ui[$name]) { throw "Missing control $name" }
}
# The network is chosen once, on the controls page's own row (the daemon's `weights`
# knob, which names the model file directly and hot-swaps). A second chooser here
# answered the same question with a second value and the two disagreed; NR_PRESET
# stays what the profile says (A) and the saved settings decide the rest.
foreach($name in @('Pages','SetupTab','ControlsTab','ControlsHeading','ControlsToggle','ControlsLaunch','ResetSettings','ControlsEffectState','ControlsRuntimeState','FrameReadout','SettingsState','KnobRows','MoreSettings','MoreKnobRows','PacingHeading','AsyncMode','GpuImagePath','GpuImageNote','EveryLabel','EveryFrame','Every1','Every2','Every3','Every4','ChangeMetric','BackendLabel','BackendChoice','BackendVulkan','BackendOpencl','BackendOpenclFast','EditCache','EditCacheFade','EditCacheNote','Dx12Async','Dx12AsyncLagLabel','Dx12AsyncLag','Dx12AsyncLag1','Dx12AsyncLag2','Dx12AsyncLag3','Dx12AsyncLag4','Dx12AsyncLag0','Dx12AsyncNote','Dx12Inproc','PacingNote','GraphsLabel','GraphsCheck','CounterLabel','CounterCheck','CounterCorner','CounterTL','CounterTR','CounterBL','CounterBR','CounterNote','GraphsNote','PresetHeading','PresetChoice','PresetA','PresetB','PresetNote','AboutTab','AboutVersion','AboutText','OpenRepository','OpenReleases','OpenIssues','UpdatesHeading','UpdateState','CheckUpdates','OpenUpdate','UpdateAtStart','UpdateNote','CreditsHeading','CreditsText','UpdateBanner','GameHeading','LibraryMode','ManualMode','LibraryPanel','RefreshGames','GameSource','GameSearch','SearchHint','GameList','OnlyNr','LibraryNote','ApiNote')) {
    $script:Ui[$name]=$script:Window.FindName($name)
    if($null -eq $script:Ui[$name]) { throw "Missing control $name" }
}
# NR's icon, which tools\make_icon.ps1 draws when the setup host is built: beside this window in a
# release, in work\ in a checkout. The window and its taskbar button show it.
foreach($icon in @((Join-Path $script:Root 'nr-setup.ico'),(Join-Path $script:Root 'work\nr-setup.ico'))) {
    if(Test-Path -LiteralPath $icon) { try { $script:Window.Icon=[Windows.Media.Imaging.BitmapFrame]::Create([Uri]::new($icon)) } catch { }; break }
}
$script:Window.Height=[Math]::Min(700,[Windows.SystemParameters]::WorkArea.Height-36)
$script:Window.Width=[Math]::Min(780,[Windows.SystemParameters]::WorkArea.Width-36)

# Light or dark: Windows' own setting for apps, unless the theme button chose one, kept in
# work\windows-wizard\ui.json. Every colour in the window is one of these brushes.
$script:Themes=@{
 light=@{Bg='#F3F5F9';Card='#FFFFFF';CardBorder='#E3E8EF';Text='#1A2433';Muted='#5B6B80';Accent='#2563EB';AccentText='#FFFFFF';Field='#FFFFFF';FieldBorder='#CBD5E1';Hover='#EEF2F7';Selected='#E0E9FB';Track='#D5DCE6';Good='#15803D';Bad='#DC2626';Warn='#B45309'}
 dark=@{Bg='#16191E';Card='#1F2329';CardBorder='#2D333B';Text='#E6E9EE';Muted='#9AA5B4';Accent='#4C8DFF';AccentText='#FFFFFF';Field='#262B32';FieldBorder='#3B424C';Hover='#2B3139';Selected='#233552';Track='#3B424C';Good='#4ADE80';Bad='#F87171';Warn='#FBBF24'}
}
$script:Theme='light'
$script:UiPrefs=Join-Path $script:Work 'ui.json'
Add-Type -Namespace NrSetup -Name Native -MemberDefinition @'
[DllImport("dwmapi.dll")] public static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);
[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hwnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
'@
function Get-SystemTheme {
    $value=(Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -Name AppsUseLightTheme -ErrorAction SilentlyContinue).AppsUseLightTheme
    if($value -eq 0) { 'dark' } else { 'light' }
}
function Set-TitleBar {
    $handle=[Windows.Interop.WindowInteropHelper]::new($script:Window).Handle
    if($handle -eq [IntPtr]::Zero) { return }
    $dark=[int]($script:Theme -eq 'dark')
    # 20 is DWMWA_USE_IMMERSIVE_DARK_MODE; Windows 10 before 20H1 knew it as 19.
    if([NrSetup.Native]::DwmSetWindowAttribute($handle,20,[ref]$dark,4) -ne 0) { $null=[NrSetup.Native]::DwmSetWindowAttribute($handle,19,[ref]$dark,4) }
    # NOSIZE|NOMOVE|NOZORDER|NOACTIVATE|FRAMECHANGED: the caption repaints at once.
    $null=[NrSetup.Native]::SetWindowPos($handle,[IntPtr]::Zero,0,0,0,0,0x37)
}
function Set-Theme([string]$Name) {
    $script:Theme=$Name
    foreach($key in $script:Themes[$Name].Keys) {
        $brush=[Windows.Media.SolidColorBrush]::new([Windows.Media.ColorConverter]::ConvertFromString($script:Themes[$Name][$key]))
        $brush.Freeze()
        $script:Window.Resources[$key]=$brush
    }
    # The sun offers the light theme, the moon the dark one.
    $script:Ui.Theme.Content=[string][char]$(if($Name -eq 'dark'){0xE706}else{0xE708})
    Set-TitleBar
}

# Windows UI culture selects the initial language. Switching never edits a profile,
# runtime setting or Steam option; only app-owned labels and messages change.
$script:Language=[Globalization.CultureInfo]::CurrentUICulture.TwoLetterISOLanguageName
if($script:Language -notin @('ru','es','zh')) { $script:Language='en' }
$script:ChangingLanguage=$false
$script:ProgressKey='ChooseFiles'
$script:RuntimeKey='RuntimeInitial'
$script:RuntimeValues=@()
$script:LastStatus=$null
$script:Strings=@{
 en=@{
  Title='DLSS-NR — setup and launch'; LanguageTip='Change the setup language.'
  Subtitle='Setup and test launch on Intel Xe2'; FilesHeading='2. Your NVIDIA DLL'
  UpdateNr='Update NR'; 'Badge.update'='NR needs updating'; 'Old.unknown'='version unknown'
  'Tip.update'='NR in this game came from another release ({0}): choose the game and press Update NR.'
  'ApiNote.update'='NR in this game came from another release ({0}): Update NR puts this release''s files in.'
  'Confirm.install'='Install NR into {0}?'; 'Confirm.update'='Update NR in {0}?'; 'Confirm.way'='NR goes in: {0}.'
  'Confirm.folder'='NR''s files go into {0}.'; 'Confirm.aside'='Set aside, and put back by Remove NR: {0}.'
  'Confirm.nothing'='None of the game''s own files is replaced.'
  InstallCancelled='Nothing was installed.'
  'Warn.nr_update'='NR in this game came from another release ({0}): installing puts this release''s files in.'
  'Warn.anticheat'='The game carries {0}: in online play it may block NR or flag the account. Play with NR offline.'
  GameHeading='1. Choose your game'; LibraryMode='My games'; ManualMode='Choose the .exe'
  SearchHint='Search your games'; SourceAll='All launchers'; OnlyNr='Only games NR runs in'; RefreshGames='Look again'
  RefreshGamesTip='Looks for your games again and reads their files anew.'; OnlyNrTip='Hides the games NR has no way into.'
  'Library.loading'='Looking for your games…'
  'Library.found'='{0} games, NR runs in {1}. Pick one and setup fills in the rest.'
  'Library.none'='No games found. Choose the game''s .exe with "Choose the .exe".'
  'Library.failed'='Could not look for games: {0}'
  'Library.python'='The list of games needs Python: choose it below.'
  'Way.d3d12.xess'='NR: DirectX 12, in front of the game''s XeSS'; 'Way.d3d12.fsr31'='NR: DirectX 12, in front of the game''s FSR 3.1'
  'Way.d3d12.optiscaler'='NR: DirectX 12, in front of OptiScaler''s upscaler'; 'Way.d3d12.optiscaler_plugin'='NR: DirectX 12, OptiScaler plugin'; 'Way.dxvk'='NR: {0} through DXVK'; 'Way.vulkan'='NR: Vulkan'
  'Reason.opengl'='NR cannot run here: the game draws with OpenGL.'
  'Reason.dx12_without_upscaler'='DirectX 12 without XeSS or FSR 3.1: NR needs one of them in the game, or OptiScaler.'
  'Reason.unknown'='No graphics API found in the game''s files.'
  'Reason.no_exe'='The game''s executable was not found: choose it with "Choose the .exe".'
  'Badge.installed'='NR installed'; 'Badge.anticheat'='Anti-cheat'; 'Source.other'='Other'
  AnticheatTip='Its anti-cheat may block NR, or flag the account in online play: use NR offline.'
  'ApiNote.d3d12.xess'='NR goes in front of the game''s XeSS: turn XeSS on in the game''s graphics options.'
  'ApiNote.d3d12.fsr31'='NR goes in front of the game''s FSR 3.1: turn FSR on in the game''s graphics options.'
  'ApiNote.d3d12.optiscaler'='NR goes in front of OptiScaler''s upscaler: keep OptiScaler set up in this game.'
  'ApiNote.d3d12.optiscaler_plugin'='NR installs as an OptiScaler plugin: choose "NR + XeSS" or "NR + FSR" in OptiScaler''s menu (Insert) and adjust NR on its NR tab.'
  'ApiNote.dxvk'='The game must run on {0}: if its options offer another API, choose {0}.'
  'ApiNote.vulkan'='The game must run on Vulkan: if its options offer another API, choose Vulkan.'
  'ApiNote.none'='This API was not found in the game''s files.'
  'ApiNote.protected'='The Xbox app keeps this game''s executable locked, so setup reads the game''s folder instead. Start the game from the Xbox app.'
  DllLabel='Your NVIDIA DLL'; GameLabel='Game executable'; PythonLabel='64-bit Python'; Browse='Browse…'
  DllTip='Choose your own nvngx_dlssnr.dll. The file is not downloaded or included in the package.'
  GameTip='The game''s .exe, 64-bit or 32-bit. For DirectX 8–11, setup puts DXVK beside it.'
  PythonTip='Choose native 64-bit Windows Python, not the MinGW/MSYS2 interpreter.'
  FindPython='Find Python'; GetPython='Python website'
  PythonHint='This release brings its own Python (the python folder), chosen automatically. Pick another 64-bit Windows Python only if you need one.'
  ConnectHeading='3. Connect NR to your game'; ApiLabel='Graphics API'; ApiVulkan='Vulkan'; ApiDxvk='DirectX 8–11 (setup adds DXVK)'; ApiD3d12='DirectX 12 (games with XeSS, FSR 3.1 or OptiScaler)'
  LaunchOptions='Launch options'
  ArgsLabel='Game arguments (optional)'; ArgsTip='Ordinary game arguments; shell commands are not executed here.'
  Fossilize='Steam shader-cache workaround for NR'
  FossilizeTip='Install NR turns off Steam''s Fossilize layer in this game. Steam Overlay remains available.'
  FirstTestHint='For the first test, start at 1280×720; the network defaults to render scale 0.4 (on Arc B-series & Core Ultra, try OpenCL Xe2 under NR controls for higher FPS). Setup puts its vulkan-1.dll beside the game (plus DXVK for DirectX 8–11), setting aside any file it replaces; for DirectX 12 it puts NR''s libxess.dll in front of XeSS, or amd_fidelityfx_dx12.dll in front of FSR 3.1 (choose that upscaler in the game). Remove NR puts everything back. Start the game as you usually do.'
  Check='Check'; Dependencies='Prepare Python'; Install='Install NR'; CompareHeading='4. Launch and compare'
  Launch='Launch game'; Enable='Enable NR'; Disable='Disable NR'
  EffectOn='Effect enabled'; EffectOff='Effect disabled'
  RuntimeInitial='The game has not been tested yet. After enabling NR, wait for processed frames.'
  FpsHint='NR adds processing to every frame and can reduce FPS substantially. Compare the same scene with the effect enabled and disabled.'
  Report='Save report'; CheckDetails='Check details'; ChooseFiles='Choose your game and your own DLL.'
  PythonMissing='Python was not found. Install Windows x64 Python or choose python.exe.'
  ActionFailed='The action could not be completed.'; NoResult='The action finished without a result. Open the details.'
  ResultMissing='No result was produced.'; FixChecks='Please fix the reported items. Open the check details.'
  StatusUnavailable='Status is currently unavailable. The last known effect state has been kept.'
  Network='Network: {0}×{1}.'; Frames='Frames'; TailFrames='Frames in the latest log section'
  Processing='The game is being processed. {0}: {1}; rejected: {2}. {3}'
  Historical='The log contains {0} processed frames; rejected: {1}. Fresh frames are not currently confirmed.'
  WaitingFrames='No fresh processed frames yet. Enter a game scene and enable NR.'
  BusyClose='Please wait for the current action to finish.'
  PickDll='Your nvngx_dlssnr.dll'; PickGame='Game executable'; PickPython='64-bit Windows Python'
  DllFilter='NVIDIA DLSS-NR DLL|nvngx_dlssnr.dll|DLL files|*.dll'; GameFilter='Game executable|*.exe'
  PythonFilter='Python interpreter|python.exe;python3.exe|Executable|*.exe'; ReportFilter='JSON report|*.json'
  ReportTitle='Save diagnostic report'
  AboutTab='About'; AboutVersion='Version {0} · build {1}'; AboutVersionDev='Development build, version {0}'
  AboutText='NVIDIA''s DLSS 5 neural rendering network, run on an Intel Xe2 GPU: in Vulkan games, in DirectX 8–11 games through DXVK, and in DirectX 12 games through their own XeSS or FSR 3.1. An independent project, not affiliated with NVIDIA or Intel. NVIDIA''s DLL and its weights are not included: setup takes them from your own copy.'
  OpenRepository='GitHub page'; OpenReleases='All releases'; OpenIssues='Report a problem'
  UpdatesHeading='Updates'; CheckUpdates='Check now'; OpenUpdate='Open the release page'
  UpdateAtStart='Check for a new version when setup starts'
  UpdateNote='Setup asks GitHub for its latest release, at most once a day, and sends nothing else. It downloads nothing: to update, use Remove NR here, extract the new ZIP into a folder of its own and install from there.'
  UpdateNotChecked='Not checked yet.'; UpdateChecking='Checking GitHub…'; UpdateCurrent='This is the latest version ({0}).'
  UpdateAvailable='Version {0} is available; you have {1}.'; UpdateFailed='Could not reach GitHub: {0}'
  UpdateUnknown='There is no version to compare: this is not a release.'; UpdateOff='The check at startup is off.'
  UpdateBanner='Version {0} is available'
  CreditsHeading='Credits and licences'
  CreditsText='DLSS-NR on Intel: uzbekunknown and contributors, Apache License 2.0. The in-game panel: Paimonshen. The network''s graph follows MLX-DLSS by iamwavecut (Apache 2.0). DXVK: Philip Rebohle and contributors (zlib). Dear ImGui: Omar Cornut (MIT). DLSS and nvngx_dlssnr.dll are NVIDIA''s, XeSS is Intel''s, FSR is AMD''s. Every notice is in this release''s LICENSE and NOTICE files and its licenses folder.'
  'Loading.discover'='Preparing setup…'; 'Loading.check'='Checking files and dependencies…'
  'Loading.dependencies'='Preparing local Python…'; 'Loading.install'='Extracting weights and installing NR…'
  'Loading.launch'='Launching the game…'
  'Loading.on'='Enabling NR…'; 'Loading.off'='Disabling NR…'
  'Loading.report'='Saving report…'; 'Loading.save'='Saving settings…'
  'Done.discover'='Ready. Choose your game and DLL.'; 'Done.check'='Checks passed. You can install NR.'
  'Done.dependencies'='Python is ready. Now install NR.'; 'Done.install'='NR installed. Start the game as you usually do, or with Launch game.'
  'Done.launch'='Launch requested. Enter a game scene.'; 'Done.install-steam'='Steam''s launch options from an earlier setup returned, and NR installed. Start the game as you usually do.'
  'Done.on'='NR enabled. Wait for the first processed frames.'
  'Done.off'='NR disabled.'; 'Done.report'='Report saved.'; 'Done.save'='Settings saved.'
  SetupTab='Setup'; ControlsTab='NR controls'; ControlsHeading='Live NR controls'
  ControlsHint='Changes save automatically after you finish adjusting. The daemon reads them between frames; no game restart is needed. Requested scale and the actual padded network size may differ.'
  ResetSettings='Reset all'; DefaultKnob='Default'; MoreSettings='More settings'; ThemeTip='Light or dark theme'
  SettingsLoading='Loading NR settings…'; SettingsReady='Current settings loaded.'; SettingsUnsaved='Changes waiting to be saved…'
  SettingsSaved='Saved. Used on the next processed frame.'; SettingsFailed='Settings could not be saved. See Setup → Check details.'
  UnsavedClose='Some NR changes were not saved. Close and discard those changes?'
  InvalidSetting='Enter a finite number within the supported range.'; FrameReadout='Last neural frame: output {0}×{1}; network {3}×{4}; processing {2} ms. This is not game FPS.'
  FrameReadoutDX12='NR input {0}×{1} · Network {2}×{3} · Waiting for input {4} ms · NR processing {5} ms'
  PackagesLater='Python works. Install NR adds numpy and safetensors to a Python of its own.'
  GameWithoutNr='The game is running without NR. Restart it; if NR still does not appear, start it with Launch game.'
  GameElevated='The game runs as administrator, and there the Windows Vulkan loader ignores where NR is, so NR cannot reach it. Close the game and start it without administrator rights, and Steam or the launcher that starts it too.'
  GameElevatedUacOff='The game runs as administrator because UAC is off, and there the Windows Vulkan loader ignores where NR is, so NR cannot reach it. NR needs UAC on, as Windows has it by default.'
  'Warn.vulkan_executable'='{0} does not load the Vulkan loader itself, and NR reaches only the .exe chosen here. If the game draws with Vulkan in another .exe, choose that one.'
  'Warn.vulkan_executable_other'='{0} does not load the Vulkan loader itself, and NR reaches only the .exe chosen here. {1} beside it does: if the game draws with Vulkan there, choose it.'
  'Warn.window_elevated'='This window runs as administrator, and so does a game started with Launch game: NR cannot reach a game that runs as administrator. Start the game, and Steam or the launcher that starts it, without administrator rights.'
  'Warn.uac_off'='UAC is off, so Windows runs every program as administrator, and NR cannot reach a game that runs so. NR needs UAC on, as Windows has it by default.'
  'Warn.optiscaler_custom'='OptiScaler''s custom upscaler {0} in {1}: NR runs after it while OptiScaler upscales with it.'
  'Warn.optiscaler_plugin'='OptiScaler plugin in {0}: choose "NR + XeSS" or "NR + FSR" in OptiScaler''s menu (Insert), and adjust NR on its NR tab.'
  SpeedTest='Speed test'; SpeedTestTip='Measures NR alone on this GPU, without a game, at four window sizes, network A and, where this release has it, B: the best it can do here. Save report carries the result.'
  'Loading.speedtest'='Measuring NR on this GPU, without a game…'; 'Done.speedtest'='Speed test saved; Save report carries it.'
  SpeedHead='The network itself on this PC ({0}), per frame:'; SpeedScale='render scale {0}: {1}'
  SpeedCase='{0}×{1} {2} ms (up to {3} fps)'
  SpeedNote='Taking each frame from the game and giving it back takes time too, and the game draws on the same GPU: in a game the frame rate is lower than these.'
  PacingHeading='Frame pacing'; PacingNote='Takes effect when the game starts next.'
  CounterLabel='Frame counter'; CounterTL='top left'; CounterTR='top right'; CounterBL='bottom left'; CounterBR='bottom right'; CounterCheck='Show in a corner'; CounterNote='The frames-per-second line, drawn over the corner you pick. Untick it and only the panel carries it.';
  GraphsCheck='Show the graphs in the corner too'; GraphsLabel='Frame graphs'
  GraphsNote='Two graphs under the frame counter: the milliseconds between frames, and the network''s own time. Always drawn in the panel; this is whether the corner window draws them too.'
  AsyncMode='Asynchronous: the network works while the game draws its next frame'
  AsyncModeTip='More frames a second, and what is on screen is one processed frame behind.'
  GpuImagePath='Keep frames on the GPU'
  GpuImagePathTip='Frames stay on the GPU from capture to the screen, with no copy through the CPU. Needs the game and the network on the same Arc, and a game on Vulkan 1.1 or newer, as DirectX games through DXVK are. Where that is not so, NR takes its usual path, and Save report says why.'
  ChangeMetric='Measure how much NR changes each frame'
  ChangeMetricTip='Writes into the daemon''s log how far NR moved each frame, for reports and tuning. Costs about 0.3 ms a frame at 1280x720 and 1 to 1.5 ms at 1920x1080, so leave it off unless you are collecting data.'
  BackendLabel='Compute backend'
  BackendVulkan='Vulkan (default, all Intel GPUs)'
  BackendOpencl='OpenCL Xe2 — exact (Arc B-series & Core Ultra)'
  BackendOpenclFast='OpenCL Xe2 — fast, lower precision (Arc B-series & Core Ultra)'
  BackendTip='Which compute runtime runs the neural network. Vulkan works on all supported GPUs. OpenCL Xe2 (2D-Block-IO + DPAS) is faster on Arc B-series and Core Ultra and falls back to Vulkan if unsupported: "exact" matches Vulkan bit-for-bit; "fast" skips intermediate E4M3 quantization for extra speed with slightly lower numerical precision. Takes effect at the next start of the game.'
  'SpeedBackend.vulkan'='Vulkan'; 'SpeedBackend.opencl'='OpenCL Xe2'; 'SpeedBackend.opencl-fast'='OpenCL Xe2 fast'
  GpuImageNote='Takes effect at the next game start. NR then works on every frame, in step: asynchronous mode and every Nth frame wait until this is off.'
  EditCache='Faster, experimental: the network on every other frame (DirectX 12)'
  EditCacheTip='The network answers every other frame, and its change is carried along the game''s motion onto the frame between, so the game runs faster. A fast turn of the camera is answered on every frame. Fine detail may pulse faintly.'
  EditCacheNote='Takes effect at once, in a running game too. For DirectX 12 games only.'
  EditCacheFade='Smooth in each new answer of the network (smoother, slower)'
  EditCacheFadeTip='With the network on every other frame, each of its new answers fades in over the frames until the next one, instead of replacing the last one at once. Fine detail pulses less, but most of the speed-up is lost.'
  Dx12Async='Async, low latency (DirectX 12)'
  Dx12AsyncTip='Runs NR without stalling the game''s GPU queue on every frame, motion-warping the latest completed answer with disocclusion release. Higher FPS and lower latency; mutually exclusive with the every-other-frame speed-up.'
  Dx12AsyncLagLabel='Async max lag'
  Dx12AsyncLagTip='Maximum frames in flight before waiting once for the daemon reply. Lower values keep NR fresher; Unbounded may starve NR on a busy GPU.'
  Dx12AsyncLag1='1 frame (freshest)'; Dx12AsyncLag2='2 frames (balanced)'; Dx12AsyncLag3='3 frames (faster)'; Dx12AsyncLag4='4 frames'; Dx12AsyncLag0='Unbounded (0)'
  Dx12AsyncNote='For DirectX 12 games only. Automatically raises daemon queue priority while active.'
  Dx12Inproc='Run NR inside the game (DirectX 12)'
  Dx12InprocTip='The network runs in the game''s own process; with this off, in nr_daemon.exe beside it. The picture is the same and the speed about the same. Inside, NR starts a little sooner, and its 600-800 MB of memory count as the game''s. If a game crashes or loses NR, try it the other way.'
  EveryLabel='Network on'; EveryTip='The frames between repeat the last result: the game runs faster, and the picture changes only on the network''s frames.'
  Every1='every frame'; Every2='every 2nd frame'; Every3='every 3rd frame'; Every4='every 4th frame'
  'Loading.pacing'='Saving frame pacing…'; 'Done.pacing'='Frame pacing saved; it takes effect when the game starts next.'
  'Done.pacing-later'='Frame pacing saved; Install NR gives it to the game.'
  PresetHeading='Network'; PresetA='A: the model NR has always run'; PresetB='B: the faster model of nvngx_dlssnr.dll 310.9.16'
  PresetTip='nvngx_dlssnr.dll 310.9.16 carries two networks: A, the model NR has always run, and B, a smaller one NVIDIA added, which takes about half of A''s time on this GPU. Install NR takes B out of that DLL beside A.'
  PresetNote='B needs nvngx_dlssnr.dll 310.9.16 or later, chosen on Setup when you press Install NR. Takes effect when the game starts next; in a DirectX 12 game that is running, at once.'
  'Loading.preset'='Saving the network…'; 'Done.preset'='Network saved; it takes effect when the game starts next.'
  'Done.preset-later'='Network saved; Install NR gives it to the game.'
  SpeedPreset='{0}, network {1}'
  'Warn.preset_b_extraction'='NR is installed with network A: network B could not be taken out of nvngx_dlssnr.dll {0}. What the extractor said is in Check details and in Save report.'
  'Loading.settings'='Loading NR settings…'; 'Loading.settings-save'='Saving NR controls…'; 'Loading.settings-reset'='Restoring NR defaults…'
  'Done.settings'='NR settings loaded.'; 'Done.settings-save'='NR settings saved.'; 'Done.settings-reset'='NR defaults restored.'
  'Knob.render_scale'='Render scale'; 'Knob.min_extent'='Minimum network side'; 'Knob.profile'='Profile'; 'Knob.intensity'='Intensity'
  'Knob.detail_strength'='Detail strength'; 'Knob.colour_strength'='Colour strength'; 'Knob.temporal'='Temporal history'
  'Knob.hold'='Hold unchanged pixels'; 'Knob.release'='Release moving pixels'; 'Knob.cut_limit'='Scene-cut threshold'
  'Hint.render_scale'='Fraction of each dimension processed by the network. Lower is cheaper, with coarser detail; minimum padding can limit the reduction.'
  'Hint.min_extent'='Minimum padded network side. 320 matches the vendor; 128 costs less for small frames and changes the surrounding mirrored context.'
  'Hint.profile'='Standard adds texture; natural and cinematic preserve more highlights; Hogwarts Legacy is that game''s own tuning by NVIDIA and its developers: milder, and faces milder still.'
  'Hint.intensity'='Blend strength: 0 keeps the game image, 1 uses the model result, above 1 exaggerates the change (NVIDIA stops at 1).'
  'Hint.detail_strength'='Strength of fine detail. Zero keeps only broad tone changes; above 1 adds more sharpening.'
  'Hint.colour_strength'='Strength of tone and colour changes. Higher values can reduce saturation; zero preserves the game tone.'
  'Hint.temporal'='How much previous output is fed back. Zero forgets history and draws frames independently.'
  'Hint.hold'='Keep the previous result where the game pixels did not change, reducing flicker in still areas.'
  'Hint.release'='Pixel change in levels of 255 that releases history. 16–24 is a useful starting range; zero disables this protection.'
  'Hint.cut_limit'='Average frame change that discards history for a scene cut. Lower reacts sooner; 1 never cuts.'
  'Knob.weights'='Network'; 'Hint.weights'='Which network the daemon runs. Unset, the installer''s network choice decides: A runs HT, B runs CC small FP8, the faster model a 310.9.16-or-later DLL carries. Naming one here overrides that and reloads the model without restarting the game; a name whose file is missing falls back to the one that is here.'
  Uninstall='Remove NR'; 'Loading.uninstall'='Removing NR from the game…'; 'Done.uninstall'='NR removed. The game folder is as it was before installation.'
  'Done.uninstall-steam'='Steam''s launch options restored and NR removed. The game folder is as it was before installation.'
  UninstallConfirm='Remove NR from this game? Setup deletes the dlss-nr folder and the files it put beside the game, and puts back the game files it set aside. If Steam still starts the game through an earlier setup''s launch options, they go back first, and Steam restarts. Your weights and settings stay in the DLSS-NR folder.'
  'Profile.standard'='Standard'; 'Profile.natural'='Natural'; 'Profile.cinematic'='Cinematic'; 'Profile.hogwarts'='Hogwarts Legacy'
  'Choice.weights.ht'='A: HT, the model this project reproduces'; 'Choice.weights.cc_small_fp8'='B: CC small FP8, the faster model'
 }
 ru=@{
  Title='DLSS-NR — установка и запуск'; LanguageTip='Выберите язык мастера.'
  Subtitle='Установка и пробный запуск на Intel Xe2'; FilesHeading='2. Ваша NVIDIA DLL'
  UpdateNr='Обновить NR'; 'Badge.update'='NR нужно обновить'; 'Old.unknown'='версия неизвестна'
  'Tip.update'='NR в этой игре от другого релиза ({0}): выберите игру и нажмите «Обновить NR».'
  'ApiNote.update'='NR в этой игре от другого релиза ({0}): «Обновить NR» положит файлы этого релиза.'
  'Confirm.install'='Установить NR в {0}?'; 'Confirm.update'='Обновить NR в {0}?'; 'Confirm.way'='Путь NR: {0}.'
  'Confirm.folder'='Файлы NR лягут в {0}.'; 'Confirm.aside'='Будут отложены и возвращены кнопкой «Удалить NR»: {0}.'
  'Confirm.nothing'='Ни один файл самой игры не заменяется.'
  InstallCancelled='Ничего не установлено.'
  'Warn.nr_update'='NR в этой игре от другого релиза ({0}): установка положит файлы этого релиза.'
  'Warn.anticheat'='В игре есть {0}: в сетевой игре он может заблокировать NR или пометить аккаунт. Играйте с NR офлайн.'
  GameHeading='1. Выберите игру'; LibraryMode='Мои игры'; ManualMode='Указать .exe'
  SearchHint='Поиск по играм'; SourceAll='Все лаунчеры'; OnlyNr='Только игры, где работает NR'; RefreshGames='Найти заново'
  RefreshGamesTip='Ищет игры заново и читает их файлы ещё раз.'; OnlyNrTip='Скрывает игры, к которым у NR нет пути.'
  'Library.loading'='Ищу ваши игры…'
  'Library.found'='Игр: {0}, NR работает в {1}. Выберите игру, остальное мастер заполнит сам.'
  'Library.none'='Игры не найдены. Укажите .exe игры кнопкой «Указать .exe».'
  'Library.failed'='Не удалось найти игры: {0}'
  'Library.python'='Для списка игр нужен Python: выберите его ниже.'
  'Way.d3d12.xess'='NR: DirectX 12, перед XeSS игры'; 'Way.d3d12.fsr31'='NR: DirectX 12, перед FSR 3.1 игры'
  'Way.d3d12.optiscaler'='NR: DirectX 12, перед апскейлером OptiScaler'; 'Way.d3d12.optiscaler_plugin'='NR: DirectX 12, плагин OptiScaler'; 'Way.dxvk'='NR: {0} через DXVK'; 'Way.vulkan'='NR: Vulkan'
  'Reason.opengl'='NR здесь не работает: игра рисует через OpenGL.'
  'Reason.dx12_without_upscaler'='DirectX 12 без XeSS и FSR 3.1: NR нужен один из них в игре или OptiScaler.'
  'Reason.unknown'='В файлах игры не найден графический API.'
  'Reason.no_exe'='Программа игры не найдена: укажите её кнопкой «Указать .exe».'
  'Badge.installed'='NR установлен'; 'Badge.anticheat'='Античит'; 'Source.other'='Другое'
  AnticheatTip='Античит игры может заблокировать NR или пометить аккаунт в сетевой игре: используйте NR офлайн.'
  'ApiNote.d3d12.xess'='NR встаёт перед XeSS игры: включите XeSS в графических настройках игры.'
  'ApiNote.d3d12.fsr31'='NR встаёт перед FSR 3.1 игры: включите FSR в графических настройках игры.'
  'ApiNote.d3d12.optiscaler'='NR встаёт перед апскейлером OptiScaler: оставьте OptiScaler в этой игре.'
  'ApiNote.d3d12.optiscaler_plugin'='NR ставится как плагин OptiScaler: выберите «NR + XeSS» или «NR + FSR» в меню OptiScaler (Insert) и настраивайте NR на его вкладке NR.'
  'ApiNote.dxvk'='Игра должна работать на {0}: если в её настройках есть другой API, выберите {0}.'
  'ApiNote.vulkan'='Игра должна работать на Vulkan: если в её настройках есть другой API, выберите Vulkan.'
  'ApiNote.none'='Этот API не найден в файлах игры.'
  'ApiNote.protected'='Приложение Xbox держит программу этой игры закрытой, поэтому мастер читает папку игры. Запускайте игру из приложения Xbox.'
  DllLabel='Ваша NVIDIA DLL'; GameLabel='Программа игры'; PythonLabel='64-битный Python'; Browse='Обзор…'
  DllTip='Выберите собственную nvngx_dlssnr.dll. Файл не скачивается и не входит в пакет.'
  GameTip='Файл .exe игры, 64- или 32-битный. Для DirectX 8–11 мастер положит рядом DXVK.'
  PythonTip='Выберите обычный 64-битный Windows Python, а не интерпретатор MinGW/MSYS2.'
  FindPython='Найти Python'; GetPython='Сайт Python'
  PythonHint='Python входит в этот релиз (папка python) и выбирается сам. Другой 64-битный Windows Python выбирайте, только если он нужен.'
  ConnectHeading='3. Подключите NR к игре'; ApiLabel='Графический API'; ApiVulkan='Vulkan'; ApiDxvk='DirectX 8–11 (мастер добавит DXVK)'; ApiD3d12='DirectX 12 (игры с XeSS, FSR 3.1 или OptiScaler)'
  LaunchOptions='Параметры запуска'
  ArgsLabel='Аргументы игры (необязательно)'; ArgsTip='Обычные аргументы игры; команды оболочки здесь не выполняются.'
  Fossilize='Обход Steam shader-cache для NR'
  FossilizeTip='«Установить NR» отключит в этой игре слой Fossilize от Steam. Steam Overlay остаётся доступен.'
  FirstTestHint='Для первого теста начните с 1280×720; по умолчанию сеть работает в масштабе 0.4 (на Arc B-серии и Core Ultra попробуйте OpenCL Xe2 во вкладке «Настройки NR» для более высокого FPS). Мастер положит рядом с игрой свою vulkan-1.dll (и DXVK для DirectX 8–11), отложив заменённые файлы; для DirectX 12 он поставит свою libxess.dll перед XeSS игры или amd_fidelityfx_dx12.dll перед FSR 3.1 (выберите этот апскейлер в игре). «Удалить NR» всё вернёт. Запускайте игру как обычно.'
  Check='Проверить'; Dependencies='Подготовить Python'; Install='Установить NR'; CompareHeading='4. Запустите и сравните'
  Launch='Запустить игру'; Enable='Включить NR'; Disable='Выключить NR'
  EffectOn='Эффект включён'; EffectOff='Эффект выключен'
  RuntimeInitial='Игра ещё не проверена. После включения NR дождитесь обработанных кадров.'
  FpsHint='NR добавляет обработку каждого кадра и может заметно снизить FPS. Сравните одну сцену с эффектом и без него.'
  Report='Сохранить отчёт'; CheckDetails='Подробности проверки'; ChooseFiles='Выберите игру и свою DLL.'
  PythonMissing='Python не найден. Установите Windows x64 Python или выберите python.exe.'
  ActionFailed='Не удалось выполнить действие.'; NoResult='Действие завершилось без результата. Откройте подробности.'
  ResultMissing='Результат отсутствует.'; FixChecks='Нужно исправить отмеченные пункты. Откройте подробности проверки.'
  StatusUnavailable='Статус сейчас недоступен. Последнее известное состояние эффекта сохранено.'
  Network='Сеть: {0}×{1}.'; Frames='Кадров'; TailFrames='Кадров в последнем участке лога'
  Processing='Игра обрабатывается. {0}: {1}; отклонено: {2}. {3}'
  Historical='В логе {0} обработанных кадров; отклонено: {1}. Свежие кадры сейчас не подтверждены.'
  WaitingFrames='Свежие обработанные кадры ещё не появились. Войдите в игровую сцену и включите NR.'
  BusyClose='Дождитесь завершения текущего действия.'
  PickDll='Ваша nvngx_dlssnr.dll'; PickGame='Программа игры'; PickPython='64-битный Windows Python'
  DllFilter='NVIDIA DLSS-NR DLL|nvngx_dlssnr.dll|Файлы DLL|*.dll'; GameFilter='Программа игры|*.exe'
  PythonFilter='Интерпретатор Python|python.exe;python3.exe|Программа|*.exe'; ReportFilter='Отчёт JSON|*.json'
  ReportTitle='Сохранить диагностический отчёт'
  AboutTab='О программе'; AboutVersion='Версия {0} · сборка {1}'; AboutVersionDev='Сборка для разработки, версия {0}'
  AboutText='Нейросеть нейрорендеринга DLSS 5 от NVIDIA на GPU Intel Xe2: в играх на Vulkan, в играх на DirectX 8–11 через DXVK и в играх на DirectX 12 через их собственный XeSS или FSR 3.1. Независимый проект, не связанный с NVIDIA или Intel. DLL NVIDIA и её веса не входят в комплект: мастер берёт их из вашей копии.'
  OpenRepository='Страница на GitHub'; OpenReleases='Все релизы'; OpenIssues='Сообщить о проблеме'
  UpdatesHeading='Обновления'; CheckUpdates='Проверить сейчас'; OpenUpdate='Открыть страницу релиза'
  UpdateAtStart='Проверять новую версию при запуске мастера'
  UpdateNote='Мастер спрашивает у GitHub последний релиз не чаще раза в день и больше ничего не отправляет. Сам он ничего не скачивает: чтобы обновиться, нажмите здесь «Удалить NR», распакуйте новый ZIP в отдельную папку и установите из неё.'
  UpdateNotChecked='Ещё не проверялось.'; UpdateChecking='Проверяю GitHub…'; UpdateCurrent='Это последняя версия ({0}).'
  UpdateAvailable='Доступна версия {0}; у вас {1}.'; UpdateFailed='Не удалось связаться с GitHub: {0}'
  UpdateUnknown='Сравнивать не с чем: это не релиз.'; UpdateOff='Проверка при запуске выключена.'
  UpdateBanner='Доступна версия {0}'
  CreditsHeading='Авторы и лицензии'
  CreditsText='DLSS-NR on Intel: uzbekunknown и участники проекта, лицензия Apache 2.0. Панель в игре: Paimonshen. Граф сети повторяет MLX-DLSS от iamwavecut (Apache 2.0). DXVK: Philip Rebohle и участники (zlib). Dear ImGui: Omar Cornut (MIT). DLSS и nvngx_dlssnr.dll принадлежат NVIDIA, XeSS принадлежит Intel, FSR принадлежит AMD. Все уведомления лежат в файлах LICENSE и NOTICE и в папке licenses этого релиза.'
  'Loading.discover'='Подготовка мастера…'; 'Loading.check'='Проверяем файлы и зависимости…'
  'Loading.dependencies'='Готовим локальный Python…'; 'Loading.install'='Извлекаем веса и устанавливаем NR…'
  'Loading.launch'='Запускаем игру…'
  'Loading.on'='Включаем NR…'; 'Loading.off'='Выключаем NR…'
  'Loading.report'='Сохраняем отчёт…'; 'Loading.save'='Сохраняем параметры…'
  'Done.discover'='Готово. Выберите игру и DLL.'; 'Done.check'='Проверка пройдена. Можно установить NR.'
  'Done.dependencies'='Python подготовлен. Теперь установите NR.'; 'Done.install'='NR установлен. Запускайте игру как обычно или кнопкой «Запустить игру».'
  'Done.launch'='Запуск запрошен. Войдите в игровую сцену.'; 'Done.install-steam'='Параметры запуска Steam от прежней версии мастера возвращены, NR установлен. Запускайте игру как обычно.'
  'Done.on'='NR включён. Дождитесь первых обработанных кадров.'
  'Done.off'='NR выключен.'; 'Done.report'='Отчёт сохранён.'; 'Done.save'='Параметры сохранены.'
  SetupTab='Установка'; ControlsTab='Настройки NR'; ControlsHeading='Настройки NR во время игры'
  ControlsHint='Изменения сохраняются автоматически после регулировки. Демон читает их между кадрами; перезапуск игры не нужен. Выбранный масштаб и фактический размер сети с дополнением могут различаться.'
  ResetSettings='Сбросить всё'; DefaultKnob='По умолчанию'; MoreSettings='Дополнительно'; ThemeTip='Светлая или тёмная тема'
  SettingsLoading='Загружаем настройки NR…'; SettingsReady='Текущие настройки загружены.'; SettingsUnsaved='Изменения ожидают сохранения…'
  SettingsSaved='Сохранено. Используется со следующего обработанного кадра.'; SettingsFailed='Не удалось сохранить. См. «Установка» → «Подробности проверки».'
  UnsavedClose='Некоторые изменения NR не сохранены. Закрыть окно и отбросить эти изменения?'
  InvalidSetting='Введите конечное число в допустимом диапазоне.'; FrameReadout='Последний нейронный кадр: выход {0}×{1}; сеть {3}×{4}; обработка {2} мс. Это не FPS игры.'
  FrameReadoutDX12='Вход NR {0}×{1} · Сеть {2}×{3} · Ожидание кадра {4} мс · Обработка NR {5} мс'
  PackagesLater='Python подходит. «Установить NR» сам поставит numpy и safetensors в свою копию Python.'
  GameWithoutNr='Игра запущена без NR. Перезапустите её; если NR так и не появится, запустите её кнопкой «Запустить игру».'
  GameElevated='Игра запущена с правами администратора: в таком процессе загрузчик Vulkan в Windows не видит NR, и NR до игры не доходит. Закройте игру и запустите её без прав администратора, а также Steam или лаунчер, который её запускает.'
  GameElevatedUacOff='Игра запущена с правами администратора, потому что UAC выключен: в таком процессе загрузчик Vulkan в Windows не видит NR, и NR до игры не доходит. NR нужен включённый UAC, как в Windows по умолчанию.'
  'Warn.vulkan_executable'='{0} сам не загружает загрузчик Vulkan, а NR работает только в выбранном здесь .exe. Если игра рисует через Vulkan в другом .exe, выберите его.'
  'Warn.vulkan_executable_other'='{0} сам не загружает загрузчик Vulkan, а NR работает только в выбранном здесь .exe. Рядом лежит {1}, который его загружает: если игра рисует через Vulkan там, выберите его.'
  'Warn.window_elevated'='Это окно запущено с правами администратора, и игра, запущенная кнопкой «Запустить игру», тоже: до игры с такими правами NR не доходит. Запускайте игру, а также Steam или лаунчер, который её запускает, без прав администратора.'
  'Warn.uac_off'='UAC выключен, поэтому Windows запускает все программы с правами администратора, и до игры с такими правами NR не доходит. NR нужен включённый UAC, как в Windows по умолчанию.'
  'Warn.optiscaler_custom'='Кастомный апскейлер OptiScaler {0} в {1}: NR работает после него, пока OptiScaler использует именно его.'
  'Warn.optiscaler_plugin'='Плагин OptiScaler в {0}: выберите «NR + XeSS» или «NR + FSR» в меню OptiScaler (Insert) и настраивайте NR на вкладке NR.'
  SpeedTest='Тест скорости'; SpeedTestTip='Измеряет NR на этой видеокарте без игры, при четырёх размерах окна, сеть A и, если она есть в этой сборке, B: лучшее, на что он здесь способен. Результат попадает в отчёт.'
  'Loading.speedtest'='Измеряем NR на этой видеокарте, без игры…'; 'Done.speedtest'='Тест скорости сохранён и попадёт в отчёт.'
  SpeedHead='Сама нейросеть на этом ПК ({0}) тратит на кадр:'; SpeedScale='масштаб рендера {0}: {1}'
  SpeedCase='{0}×{1} — {2} мс (до {3} fps)'
  SpeedNote='Захват кадра из игры и его возврат тоже занимают время, а игра рисует на той же видеокарте, поэтому fps в игре будет ниже этих значений.'
  PacingHeading='Подача кадров'; PacingNote='Применится при следующем запуске игры.'
  CounterLabel='Счётчик кадров'; CounterTL='сверху слева'; CounterTR='сверху справа'; CounterBL='снизу слева'; CounterBR='снизу справа'; CounterCheck='Показывать в углу'; CounterNote='Строка кадров в секунду поверх выбранного угла. Сними отметку — останется только панель.';
  GraphsCheck='Показывать графики и в углу'; GraphsLabel='Графики времени кадра'
  GraphsNote='Два графика под счётчиком кадров: миллисекунды между кадрами и время самой сети. В панели рисуются всегда; здесь — рисует ли их также окно в углу.'
  AsyncMode='Асинхронно: сеть работает, пока игра рисует следующий кадр'
  AsyncModeTip='Больше кадров в секунду, а на экране результат на один обработанный кадр позже.'
  GpuImagePath='Кадры остаются на GPU'
  GpuImagePathTip='Кадры остаются на GPU от захвата до экрана, без копии через процессор. Нужны игра и сеть на одной Arc и игра на Vulkan 1.1 или новее, как игры DirectX через DXVK. Где это не так, NR идёт обычным путём, а «Сохранить отчёт» говорит почему.'
  ChangeMetric='Считать, насколько NR меняет каждый кадр'
  ChangeMetricTip='Пишет в журнал демона, насколько NR изменил каждый кадр, — для отчётов и настройки. Стоит около 0,3 мс на кадр в 1280x720 и 1–1,5 мс в 1920x1080, поэтому включайте только для сбора данных.'
  BackendLabel='Вычислительный бэкенд'
  BackendVulkan='Vulkan (по умолчанию, все Intel GPU)'
  BackendOpencl='OpenCL Xe2 — точный (Arc B-серия и Core Ultra)'
  BackendOpenclFast='OpenCL Xe2 — быстрый, ниже точность (Arc B / Core Ultra)'
  BackendTip='Какой вычислительный бэкенд запускает нейросеть. Vulkan работает на всех поддерживаемых GPU. OpenCL Xe2 (2D-Block-IO + DPAS) быстрее на Arc B-серии и Core Ultra и сам откатывается на Vulkan при отсутствии поддержки: «точный» совпадает с Vulkan побитово; «быстрый» пропускает промежуточное квантование E4M3 ради большей скорости с чуть меньшей точностью. Применится при следующем запуске игры.'
  'SpeedBackend.vulkan'='Vulkan'; 'SpeedBackend.opencl'='OpenCL Xe2'; 'SpeedBackend.opencl-fast'='OpenCL Xe2 быстрый'
  GpuImageNote='Применится при следующем запуске игры. NR тогда работает на каждом кадре, синхронно: асинхронный режим и сеть на каждом N-м кадре ждут, пока это выключено.'
  EditCache='Быстрее, экспериментально: сеть через кадр (DirectX 12)'
  EditCacheTip='Сеть отвечает через кадр, а её правка переносится по движению игры на кадр между ними, и игра идёт быстрее. На быстром повороте камеры сеть отвечает на каждом кадре. Мелкие детали могут слегка пульсировать.'
  EditCacheNote='Применяется сразу, и в запущенной игре тоже. Только для игр на DirectX 12.'
  EditCacheFade='Плавно вводить каждый новый ответ сети (плавнее, но медленнее)'
  EditCacheFadeTip='Когда сеть работает через кадр, каждый её новый ответ вводится плавно за кадры до следующего, а не сменяет прежний сразу. Мелкие детали пульсируют меньше, но большая часть ускорения теряется.'
  Dx12Async='Асинхронный режим, низкая задержка (DirectX 12)'
  Dx12AsyncTip='Игра не ждёт ответа NR на каждом кадре: последний готовый ответ переносится на новые кадры по движению в игре. FPS выше, задержка ниже, но при движении камеры эффект слабее. Вместе с режимом «сеть через кадр» не работает.'
  Dx12AsyncLagLabel='Отставание NR, макс.'
  Dx12AsyncLagTip='На сколько кадров NR может отстать, прежде чем игра один раз его подождёт. Чем меньше, тем свежее эффект. Без ограничения ответы NR при полной загрузке GPU могут приходить очень редко.'
  Dx12AsyncLag1='1 кадр (макс. свежесть)'; Dx12AsyncLag2='2 кадра (баланс)'; Dx12AsyncLag3='3 кадра (быстрее)'; Dx12AsyncLag4='4 кадра'; Dx12AsyncLag0='Без ограничения (0)'
  Dx12AsyncNote='Только для игр на DirectX 12. Пока режим включён, приоритет NR на GPU повышен.'
  Dx12Inproc='NR внутри игры (DirectX 12)'
  Dx12InprocTip='Сеть работает в процессе самой игры, а если выключить — в отдельном nr_daemon.exe рядом. Картинка одинаковая, скорость почти одинаковая. Внутри игры NR запускается чуть быстрее, а его 600–800 МБ памяти числятся за игрой. Если игра вылетает или NR пропадает, попробуйте другой вариант.'
  EveryLabel='Сеть на'; EveryTip='Кадры между ними повторяют последний результат: игра идёт быстрее, а картинка меняется только на кадрах сети.'
  Every1='каждом кадре'; Every2='каждом 2-м кадре'; Every3='каждом 3-м кадре'; Every4='каждом 4-м кадре'
  'Loading.pacing'='Сохраняем подачу кадров…'; 'Done.pacing'='Подача кадров сохранена и применится при следующем запуске игры.'
  'Done.pacing-later'='Подача кадров сохранена; «Установить NR» передаст её игре.'
  PresetHeading='Нейросеть'; PresetA='A: модель, с которой NR работал всегда'; PresetB='B: быстрая модель из nvngx_dlssnr.dll 310.9.16'
  PresetTip='В nvngx_dlssnr.dll 310.9.16 две сети: A — модель, с которой NR работал всегда, и B — меньшая, добавленная NVIDIA; на этой видеокарте она тратит примерно половину времени A. «Установить NR» извлекает B из этой DLL рядом с A.'
  PresetNote='Для B нужна nvngx_dlssnr.dll 310.9.16 или новее, выбранная на вкладке «Установка» при нажатии «Установить NR». Применится при следующем запуске игры, а в запущенной игре на DirectX 12 — сразу.'
  'Loading.preset'='Сохраняем выбор нейросети…'; 'Done.preset'='Нейросеть сохранена и применится при следующем запуске игры.'
  'Done.preset-later'='Нейросеть сохранена; «Установить NR» передаст её игре.'
  SpeedPreset='{0}, сеть {1}'
  'Warn.preset_b_extraction'='NR установлен с сетью A: сеть B не удалось извлечь из nvngx_dlssnr.dll {0}. Что сообщил извлекатель, есть в «Подробностях проверки» и в «Сохранить отчёт».'
  'Loading.settings'='Загружаем настройки NR…'; 'Loading.settings-save'='Сохраняем настройки NR…'; 'Loading.settings-reset'='Возвращаем настройки NR…'
  'Done.settings'='Настройки NR загружены.'; 'Done.settings-save'='Настройки NR сохранены.'; 'Done.settings-reset'='Настройки NR сброшены.'
  'Knob.render_scale'='Масштаб сети'; 'Knob.min_extent'='Минимальная сторона сети'; 'Knob.profile'='Профиль'; 'Knob.intensity'='Интенсивность'
  'Knob.detail_strength'='Сила деталей'; 'Knob.colour_strength'='Сила цвета'; 'Knob.temporal'='История кадров'
  'Knob.hold'='Удержание неподвижных пикселей'; 'Knob.release'='Освобождение при движении'; 'Knob.cut_limit'='Порог смены сцены'
  'Hint.render_scale'='Доля каждой стороны, которую обрабатывает сеть. Меньше — дешевле и грубее детали; минимальное дополнение может ограничить уменьшение.'
  'Hint.min_extent'='Минимальная сторона сети с дополнением. 320 соответствует NVIDIA; 128 дешевле на малых кадрах и меняет зеркальное окружение сцены.'
  'Hint.profile'='Стандартный добавляет текстуру; естественный и кинематографический лучше сохраняют светлые участки; Hogwarts Legacy — настройка этой игры от NVIDIA и её разработчиков: мягче, а лица ещё мягче.'
  'Hint.intensity'='Смешивание: 0 оставляет картинку игры, 1 использует результат модели, выше 1 преувеличивает изменения (у NVIDIA предел 1).'
  'Hint.detail_strength'='Сила мелких деталей. Ноль оставляет только тональные изменения; выше 1 усиливает резкость.'
  'Hint.colour_strength'='Сила тональных и цветовых изменений. Большие значения могут снижать насыщенность; ноль сохраняет тон игры.'
  'Hint.temporal'='Доля предыдущего результата в новом кадре. Ноль забывает историю и обрабатывает кадры независимо.'
  'Hint.hold'='Сохраняет предыдущий результат там, где пиксели игры не менялись, уменьшая мерцание неподвижных участков.'
  'Hint.release'='Изменение пикселя в уровнях из 255, которое освобождает историю. Начните с 16–24; ноль выключает эту защиту.'
  'Hint.cut_limit'='Среднее изменение кадра для сброса истории при смене сцены. Меньше — быстрее реагирует; 1 никогда не сбрасывает.'
  'Knob.weights'='Сеть'; 'Hint.weights'='Какую сеть запускает демон. Не задано — решает выбор сети в установщике: A запускает HT, B — CC small FP8, быструю модель из DLL 310.9.16 или новее. Заданное здесь имя имеет приоритет, и модель перезагружается без перезапуска игры; имя без файла откатывается к тому, что есть.'
  Uninstall='Удалить NR'; 'Loading.uninstall'='Удаляем NR из игры…'; 'Done.uninstall'='NR удалён. Папка игры такая же, как до установки.'
  'Done.uninstall-steam'='Параметры запуска Steam возвращены, NR удалён. Папка игры такая же, как до установки.'
  UninstallConfirm='Удалить NR из этой игры? Мастер удалит папку dlss-nr и файлы, которые положил рядом с игрой, и вернёт отложенные файлы игры. Если Steam ещё запускает игру с параметрами от прежней версии мастера, сначала вернутся они, и Steam перезапустится. Веса и настройки останутся в папке DLSS-NR.'
  'Profile.standard'='Стандартный'; 'Profile.natural'='Естественный'; 'Profile.cinematic'='Кинематографический'; 'Profile.hogwarts'='Hogwarts Legacy'
  'Choice.weights.ht'='A: HT, модель, которую воспроизводит проект'; 'Choice.weights.cc_small_fp8'='B: CC small FP8, быстрая модель'
 }
 es=@{
  Title='DLSS-NR — instalación e inicio'; LanguageTip='Cambie el idioma del instalador.'
  Subtitle='Instalación y prueba en Intel Xe2'; FilesHeading='2. Su DLL de NVIDIA'
  UpdateNr='Actualizar NR'; 'Badge.update'='NR por actualizar'; 'Old.unknown'='versión desconocida'
  'Tip.update'='NR en este juego viene de otra versión ({0}): elija el juego y pulse Actualizar NR.'
  'ApiNote.update'='NR en este juego viene de otra versión ({0}): Actualizar NR pone los archivos de esta.'
  'Confirm.install'='¿Instalar NR en {0}?'; 'Confirm.update'='¿Actualizar NR en {0}?'; 'Confirm.way'='Vía de NR: {0}.'
  'Confirm.folder'='Los archivos de NR van a {0}.'; 'Confirm.aside'='Se apartan, y Quitar NR los devuelve: {0}.'
  'Confirm.nothing'='No se reemplaza ningún archivo propio del juego.'
  InstallCancelled='No se instaló nada.'
  'Warn.nr_update'='NR en este juego viene de otra versión ({0}): la instalación pone los archivos de esta.'
  'Warn.anticheat'='El juego lleva {0}: en línea puede bloquear NR o marcar la cuenta. Juegue con NR sin conexión.'
  GameHeading='1. Elija su juego'; LibraryMode='Mis juegos'; ManualMode='Elegir el .exe'
  SearchHint='Buscar en sus juegos'; SourceAll='Todas las tiendas'; OnlyNr='Solo juegos con NR'; RefreshGames='Buscar de nuevo'
  RefreshGamesTip='Vuelve a buscar sus juegos y a leer sus archivos.'; OnlyNrTip='Oculta los juegos en los que NR no puede entrar.'
  'Library.loading'='Buscando sus juegos…'
  'Library.found'='{0} juegos, NR funciona en {1}. Elija uno y el instalador completa el resto.'
  'Library.none'='No se encontraron juegos. Elija el .exe del juego con «Elegir el .exe».'
  'Library.failed'='No se pudieron buscar juegos: {0}'
  'Library.python'='La lista de juegos necesita Python: elíjalo abajo.'
  'Way.d3d12.xess'='NR: DirectX 12, delante del XeSS del juego'; 'Way.d3d12.fsr31'='NR: DirectX 12, delante del FSR 3.1 del juego'
  'Way.d3d12.optiscaler'='NR: DirectX 12, delante del escalador de OptiScaler'; 'Way.d3d12.optiscaler_plugin'='NR: DirectX 12, complemento de OptiScaler'; 'Way.dxvk'='NR: {0} mediante DXVK'; 'Way.vulkan'='NR: Vulkan'
  'Reason.opengl'='NR no funciona aquí: el juego dibuja con OpenGL.'
  'Reason.dx12_without_upscaler'='DirectX 12 sin XeSS ni FSR 3.1: NR necesita uno de ellos en el juego, u OptiScaler.'
  'Reason.unknown'='No se encontró ninguna API gráfica en los archivos del juego.'
  'Reason.no_exe'='No se encontró el ejecutable del juego: elíjalo con «Elegir el .exe».'
  'Badge.installed'='NR instalado'; 'Badge.anticheat'='Antitrampas'; 'Source.other'='Otro'
  AnticheatTip='Su antitrampas puede bloquear NR o marcar la cuenta en el juego en línea: use NR sin conexión.'
  'ApiNote.d3d12.xess'='NR se coloca delante del XeSS del juego: active XeSS en las opciones gráficas del juego.'
  'ApiNote.d3d12.fsr31'='NR se coloca delante del FSR 3.1 del juego: active FSR en las opciones gráficas del juego.'
  'ApiNote.d3d12.optiscaler'='NR se coloca delante del escalador de OptiScaler: mantenga OptiScaler en este juego.'
  'ApiNote.d3d12.optiscaler_plugin'='NR se instala como complemento de OptiScaler: elija «NR + XeSS» o «NR + FSR» en el menú de OptiScaler (Insert) y ajuste NR en su pestaña NR.'
  'ApiNote.dxvk'='El juego debe funcionar con {0}: si sus opciones ofrecen otra API, elija {0}.'
  'ApiNote.vulkan'='El juego debe funcionar con Vulkan: si sus opciones ofrecen otra API, elija Vulkan.'
  'ApiNote.none'='Esta API no se encontró en los archivos del juego.'
  'ApiNote.protected'='La aplicación Xbox mantiene bloqueado el ejecutable de este juego, así que el instalador lee su carpeta. Inicie el juego desde la aplicación Xbox.'
  DllLabel='Su DLL de NVIDIA'; GameLabel='Ejecutable del juego'; PythonLabel='Python de 64 bits'; Browse='Examinar…'
  DllTip='Elija su propio nvngx_dlssnr.dll. El archivo no se descarga ni se incluye en el paquete.'
  GameTip='El .exe del juego, de 64 o 32 bits. Para DirectX 8–11, el instalador pone DXVK a su lado.'
  PythonTip='Elija Python nativo de Windows de 64 bits, no el intérprete de MinGW/MSYS2.'
  FindPython='Buscar Python'; GetPython='Sitio web de Python'
  PythonHint='Esta versión trae su propio Python (la carpeta python), que se elige solo. Elija otro Python de Windows de 64 bits solo si lo necesita.'
  ConnectHeading='3. Conecte NR a su juego'; ApiLabel='API gráfica'; ApiVulkan='Vulkan'; ApiDxvk='DirectX 8–11 (el instalador añade DXVK)'; ApiD3d12='DirectX 12 (juegos con XeSS, FSR 3.1 u OptiScaler)'
  LaunchOptions='Opciones de inicio'
  ArgsLabel='Argumentos del juego (opcional)'; ArgsTip='Argumentos normales del juego; aquí no se ejecutan comandos de la consola.'
  Fossilize='Solución para la caché de sombreadores de Steam con NR'
  FossilizeTip='Instalar NR desactiva la capa Fossilize de Steam en este juego. El Steam Overlay sigue disponible.'
  FirstTestHint='Para la primera prueba, empiece en 1280×720; la red arranca con escala 0.4 (en Arc serie B y Core Ultra, pruebe OpenCL Xe2 en Controles de NR para más FPS). El instalador pone su vulkan-1.dll junto al juego (y DXVK para DirectX 8–11), guardando aparte los archivos que reemplaza; para DirectX 12 coloca su libxess.dll delante de XeSS o amd_fidelityfx_dx12.dll delante de FSR 3.1 (elija ese escalador en el juego). Quitar NR lo devuelve todo. Inicie el juego como siempre.'
  Check='Comprobar'; Dependencies='Preparar Python'; Install='Instalar NR'; CompareHeading='4. Inicie y compare'
  Launch='Iniciar el juego'; Enable='Activar NR'; Disable='Desactivar NR'
  EffectOn='Efecto activado'; EffectOff='Efecto desactivado'
  RuntimeInitial='El juego aún no se ha probado. Después de activar NR, espere a los fotogramas procesados.'
  FpsHint='NR añade procesamiento a cada fotograma y puede bajar mucho los FPS. Compare la misma escena con el efecto activado y desactivado.'
  Report='Guardar informe'; CheckDetails='Detalles de la comprobación'; ChooseFiles='Elija su juego y su propia DLL.'
  PythonMissing='No se encontró Python. Instale Python para Windows x64 o elija python.exe.'
  ActionFailed='No se pudo completar la acción.'; NoResult='La acción terminó sin resultado. Abra los detalles.'
  ResultMissing='No se generó ningún resultado.'; FixChecks='Corrija los puntos señalados. Abra los detalles de la comprobación.'
  StatusUnavailable='El estado no está disponible ahora. Se mantiene el último estado conocido del efecto.'
  Network='Red: {0}×{1}.'; Frames='Fotogramas'; TailFrames='Fotogramas en la última parte del registro'
  Processing='El juego se está procesando. {0}: {1}; rechazados: {2}. {3}'
  Historical='El registro contiene {0} fotogramas procesados; rechazados: {1}. No hay fotogramas recientes confirmados.'
  WaitingFrames='Todavía no hay fotogramas procesados recientes. Entre en una escena del juego y active NR.'
  BusyClose='Espere a que termine la acción en curso.'
  PickDll='Su nvngx_dlssnr.dll'; PickGame='Ejecutable del juego'; PickPython='Python de Windows de 64 bits'
  DllFilter='DLL de NVIDIA DLSS-NR|nvngx_dlssnr.dll|Archivos DLL|*.dll'; GameFilter='Ejecutable del juego|*.exe'
  PythonFilter='Intérprete de Python|python.exe;python3.exe|Ejecutable|*.exe'; ReportFilter='Informe JSON|*.json'
  ReportTitle='Guardar el informe de diagnóstico'
  AboutTab='Acerca de'; AboutVersion='Versión {0} · compilación {1}'; AboutVersionDev='Compilación de desarrollo, versión {0}'
  AboutText='La red de renderizado neuronal DLSS 5 de NVIDIA en una GPU Intel Xe2: en juegos Vulkan, en juegos DirectX 8–11 a través de DXVK y en juegos DirectX 12 a través de su propio XeSS o FSR 3.1. Un proyecto independiente, sin relación con NVIDIA ni con Intel. La DLL de NVIDIA y sus pesos no se incluyen: el instalador los toma de su propia copia.'
  OpenRepository='Página en GitHub'; OpenReleases='Todas las versiones'; OpenIssues='Informar de un problema'
  UpdatesHeading='Actualizaciones'; CheckUpdates='Comprobar ahora'; OpenUpdate='Abrir la página de la versión'
  UpdateAtStart='Buscar una versión nueva al iniciar el instalador'
  UpdateNote='El instalador pregunta a GitHub por su última versión, como mucho una vez al día, y no envía nada más. No descarga nada: para actualizar, use aquí Quitar NR, descomprima el ZIP nuevo en una carpeta propia e instale desde ella.'
  UpdateNotChecked='Aún no se ha comprobado.'; UpdateChecking='Comprobando GitHub…'; UpdateCurrent='Esta es la última versión ({0}).'
  UpdateAvailable='Hay disponible la versión {0}; usted tiene la {1}.'; UpdateFailed='No se pudo contactar con GitHub: {0}'
  UpdateUnknown='No hay versión que comparar: esto no es una versión publicada.'; UpdateOff='La comprobación al iniciar está desactivada.'
  UpdateBanner='Versión {0} disponible'
  CreditsHeading='Créditos y licencias'
  CreditsText='DLSS-NR on Intel: uzbekunknown y colaboradores, licencia Apache 2.0. El panel del juego: Paimonshen. El grafo de la red sigue MLX-DLSS de iamwavecut (Apache 2.0). DXVK: Philip Rebohle y colaboradores (zlib). Dear ImGui: Omar Cornut (MIT). DLSS y nvngx_dlssnr.dll son de NVIDIA; XeSS es de Intel; FSR es de AMD. Todos los avisos están en los archivos LICENSE y NOTICE y en la carpeta licenses de esta versión.'
  'Loading.discover'='Preparando el instalador…'; 'Loading.check'='Comprobando archivos y dependencias…'
  'Loading.dependencies'='Preparando el Python local…'; 'Loading.install'='Extrayendo los pesos e instalando NR…'
  'Loading.launch'='Iniciando el juego…'
  'Loading.on'='Activando NR…'; 'Loading.off'='Desactivando NR…'
  'Loading.report'='Guardando el informe…'; 'Loading.save'='Guardando la configuración…'
  'Done.discover'='Listo. Elija su juego y su DLL.'; 'Done.check'='Comprobación superada. Ya puede instalar NR.'
  'Done.dependencies'='Python está listo. Ahora instale NR.'; 'Done.install'='NR instalado. Inicie el juego como siempre, o con Iniciar el juego.'
  'Done.launch'='Inicio solicitado. Entre en una escena del juego.'; 'Done.install-steam'='Se restauraron las opciones de inicio de Steam de un instalador anterior y se instaló NR. Inicie el juego como siempre.'
  'Done.on'='NR activado. Espere a los primeros fotogramas procesados.'
  'Done.off'='NR desactivado.'; 'Done.report'='Informe guardado.'; 'Done.save'='Configuración guardada.'
  SetupTab='Instalación'; ControlsTab='Controles de NR'; ControlsHeading='Controles de NR durante el juego'
  ControlsHint='Los cambios se guardan solos al terminar de ajustar. El proceso de NR los lee entre fotogramas; no hace falta reiniciar el juego. La escala elegida y el tamaño real de la red con relleno pueden diferir.'
  ResetSettings='Restablecer todo'; DefaultKnob='Por defecto'; MoreSettings='Más ajustes'; ThemeTip='Tema claro u oscuro'
  SettingsLoading='Cargando la configuración de NR…'; SettingsReady='Configuración actual cargada.'; SettingsUnsaved='Cambios pendientes de guardar…'
  SettingsSaved='Guardado. Se usará en el siguiente fotograma procesado.'; SettingsFailed='No se pudo guardar la configuración. Vea Instalación → Detalles de la comprobación.'
  UnsavedClose='Algunos cambios de NR no se guardaron. ¿Cerrar y descartar esos cambios?'
  InvalidSetting='Escriba un número finito dentro del rango admitido.'; FrameReadout='Último fotograma neuronal: salida {0}×{1}; red {3}×{4}; procesamiento {2} ms. Esto no son los FPS del juego.'
  FrameReadoutDX12='Entrada de NR {0}×{1} · Red {2}×{3} · Espera del fotograma {4} ms · Procesamiento de NR {5} ms'
  PackagesLater='Python sirve. Instalar NR añade numpy y safetensors a una copia propia de Python.'
  GameWithoutNr='El juego se está ejecutando sin NR. Reinícielo; si NR sigue sin aparecer, inícielo con Iniciar el juego.'
  GameElevated='El juego se ejecuta como administrador, y ahí el cargador de Vulkan de Windows ignora dónde está NR, así que NR no llega a él. Cierre el juego e inícielo sin derechos de administrador, y también Steam o el lanzador que lo inicia.'
  GameElevatedUacOff='El juego se ejecuta como administrador porque el UAC está desactivado, y ahí el cargador de Vulkan de Windows ignora dónde está NR, así que NR no llega a él. NR necesita el UAC activado, como viene en Windows.'
  'Warn.vulkan_executable'='{0} no carga por sí mismo el cargador de Vulkan, y NR solo llega al .exe elegido aquí. Si el juego dibuja con Vulkan en otro .exe, elija ese.'
  'Warn.vulkan_executable_other'='{0} no carga por sí mismo el cargador de Vulkan, y NR solo llega al .exe elegido aquí. {1}, a su lado, sí lo carga: si el juego dibuja con Vulkan allí, elíjalo.'
  'Warn.window_elevated'='Esta ventana se ejecuta como administrador, y también un juego iniciado con Iniciar el juego: NR no llega a un juego que se ejecuta como administrador. Inicie el juego, y Steam o el lanzador que lo inicia, sin derechos de administrador.'
  'Warn.uac_off'='El UAC está desactivado, así que Windows ejecuta todos los programas como administrador, y NR no llega a un juego que se ejecuta así. NR necesita el UAC activado, como viene en Windows.'
  'Warn.optiscaler_custom'='Escalador personalizado de OptiScaler {0}, en {1}: NR se ejecuta después de él mientras OptiScaler escale con él.'
  'Warn.optiscaler_plugin'='Complemento de OptiScaler en {0}: elija «NR + XeSS» o «NR + FSR» en el menú de OptiScaler (Insert) y ajuste NR en su pestaña NR.'
  SpeedTest='Prueba de velocidad'; SpeedTestTip='Mide NR solo en esta GPU, sin juego, con cuatro tamaños de ventana, la red A y, si esta versión la trae, la B: lo mejor que puede hacer aquí. El informe incluye el resultado.'
  'Loading.speedtest'='Midiendo NR en esta GPU, sin juego…'; 'Done.speedtest'='Prueba de velocidad guardada; el informe la incluye.'
  SpeedHead='La red neuronal por sí sola en este PC ({0}), por fotograma:'; SpeedScale='escala de renderizado {0}: {1}'
  SpeedCase='{0}×{1} {2} ms (hasta {3} fps)'
  SpeedNote='Tomar cada fotograma del juego y devolverlo también lleva tiempo, y el juego dibuja en la misma GPU: en un juego los FPS son más bajos que estos.'
  PacingHeading='Ritmo de fotogramas'; PacingNote='Se aplica la próxima vez que se inicie el juego.'
  CounterLabel='Contador de fotogramas'; CounterTL='arriba a la izquierda'; CounterTR='arriba a la derecha'; CounterBL='abajo a la izquierda'; CounterBR='abajo a la derecha'; CounterCheck='Mostrar en una esquina'; CounterNote='La línea de fotogramas por segundo sobre la esquina que elijas. Desmárcala y solo el panel la lleva.';
  GraphsCheck='Mostrar los gráficos también en la esquina'; GraphsLabel='Gráficos de tiempo de fotograma'
  GraphsNote='Dos gráficos bajo el contador de fotogramas: los milisegundos entre fotogramas y el tiempo de la propia red. En el panel se dibujan siempre; esto decide si la ventana de la esquina también los dibuja.'
  AsyncMode='Asíncrono: la red trabaja mientras el juego dibuja el siguiente fotograma'
  AsyncModeTip='Más fotogramas por segundo, y lo que se ve va un fotograma procesado por detrás.'
  GpuImagePath='Los fotogramas permanecen en la GPU'
  GpuImagePathTip='Los fotogramas permanecen en la GPU desde la captura hasta la pantalla, sin copia por la CPU. Requiere el juego y la red en la misma Arc, y un juego con Vulkan 1.1 o posterior, como los juegos DirectX a través de DXVK. Si no es así, NR usa su ruta habitual y «Guardar informe» dice por qué.'
  ChangeMetric='Medir cuánto cambia NR cada fotograma'
  ChangeMetricTip='Escribe en el registro del daemon cuánto cambió NR cada fotograma, para informes y ajustes. Cuesta unos 0,3 ms por fotograma a 1280x720 y de 1 a 1,5 ms a 1920x1080, así que déjelo desactivado salvo para recoger datos.'
  BackendLabel='Motor de cálculo'
  BackendVulkan='Vulkan (por defecto, todas las GPU Intel)'
  BackendOpencl='OpenCL Xe2 — exacto (Arc serie B y Core Ultra)'
  BackendOpenclFast='OpenCL Xe2 — rápido, menor precisión (Arc serie B / Core Ultra)'
  BackendTip='Qué motor ejecuta la red neuronal. Vulkan funciona en todas las GPU compatibles. OpenCL Xe2 (2D-Block-IO + DPAS) es más rápido en Arc serie B y Core Ultra y vuelve automáticamente a Vulkan si no es compatible: «exacto» coincide bit a bit con Vulkan; «rápido» omite la cuantización intermedia E4M3 para ganar velocidad con algo menos de precisión. Se aplica en el próximo inicio del juego.'
  'SpeedBackend.vulkan'='Vulkan'; 'SpeedBackend.opencl'='OpenCL Xe2'; 'SpeedBackend.opencl-fast'='OpenCL Xe2 rápido'
  GpuImageNote='Se aplica al próximo inicio del juego. NR trabaja entonces en cada fotograma y en sincronía: el modo asíncrono y la red cada N fotogramas esperan a que esto se desactive.'
  EditCache='Más rápido, experimental: la red en fotogramas alternos (DirectX 12)'
  EditCacheTip='La red responde en fotogramas alternos, y su cambio se lleva con el movimiento del juego al fotograma intermedio, así que el juego va más rápido. Un giro rápido de la cámara se responde en cada fotograma. Los detalles finos pueden latir levemente.'
  EditCacheNote='Se aplica al momento, también con el juego abierto. Solo para juegos DirectX 12.'
  EditCacheFade='Introducir poco a poco cada respuesta nueva de la red (más suave, más lento)'
  EditCacheFadeTip='Con la red en fotogramas alternos, cada respuesta nueva entra poco a poco en los fotogramas hasta la siguiente, en lugar de sustituir a la anterior de golpe. Los detalles finos laten menos, pero se pierde la mayor parte de la mejora de velocidad.'
  Dx12Async='Asíncrono, baja latencia (DirectX 12)'
  Dx12AsyncTip='Ejecuta NR sin bloquear la cola GPU del juego en cada fotograma, reproyectando la última respuesta terminada por movimiento con liberación de desoclusión. Más FPS y menor latencia; excluye el modo de fotogramas alternos.'
  Dx12AsyncLagLabel='Retardo máx. async'
  Dx12AsyncLagTip='Máximo de fotogramas en vuelo antes de esperar una vez la respuesta del demonio. Valores bajos mantienen NR más reciente; Sin límite puede dejar sin turnos a NR en GPU saturadas.'
  Dx12AsyncLag1='1 fotograma (más fresco)'; Dx12AsyncLag2='2 fotogramas (equilibrado)'; Dx12AsyncLag3='3 fotogramas (más rápido)'; Dx12AsyncLag4='4 fotogramas'; Dx12AsyncLag0='Sin límite (0)'
  Dx12AsyncNote='Solo para juegos DirectX 12. Eleva automáticamente la prioridad de cola del demonio.'
  Dx12Inproc='Ejecutar NR dentro del juego (DirectX 12)'
  Dx12InprocTip='La red se ejecuta en el propio proceso del juego; si se desactiva, en nr_daemon.exe junto a él. La imagen es la misma y la velocidad, casi igual. Dentro del juego, NR arranca un poco antes, y sus 600-800 MB de memoria cuentan como del juego. Si un juego se cierra solo o pierde NR, prueba la otra opción.'
  EveryLabel='Red en'; EveryTip='Los fotogramas intermedios repiten el último resultado: el juego va más rápido, y la imagen cambia solo en los fotogramas de la red.'
  Every1='cada fotograma'; Every2='uno de cada 2 fotogramas'; Every3='uno de cada 3 fotogramas'; Every4='uno de cada 4 fotogramas'
  'Loading.pacing'='Guardando el ritmo de fotogramas…'; 'Done.pacing'='Ritmo de fotogramas guardado; se aplica la próxima vez que se inicie el juego.'
  'Done.pacing-later'='Ritmo de fotogramas guardado; Instalar NR se lo pasa al juego.'
  PresetHeading='Red neuronal'; PresetA='A: el modelo con el que NR funciona desde siempre'; PresetB='B: el modelo rápido de nvngx_dlssnr.dll 310.9.16'
  PresetTip='nvngx_dlssnr.dll 310.9.16 trae dos redes: A, el modelo con el que NR funciona desde siempre, y B, uno más pequeño que añadió NVIDIA, que en esta GPU tarda más o menos la mitad que A. Instalar NR extrae B de esa DLL junto a A.'
  PresetNote='B necesita nvngx_dlssnr.dll 310.9.16 o posterior, elegida en Instalación al pulsar Instalar NR. Se aplica la próxima vez que se inicie el juego, y en un juego DirectX 12 en marcha, al instante.'
  'Loading.preset'='Guardando la red neuronal…'; 'Done.preset'='Red neuronal guardada; se aplica la próxima vez que se inicie el juego.'
  'Done.preset-later'='Red neuronal guardada; Instalar NR se la pasa al juego.'
  SpeedPreset='{0}, red {1}'
  'Warn.preset_b_extraction'='NR está instalado con la red A: no se pudo extraer la red B de nvngx_dlssnr.dll {0}. Lo que dijo el extractor está en Detalles de la comprobación y en Guardar informe.'
  'Loading.settings'='Cargando la configuración de NR…'; 'Loading.settings-save'='Guardando los controles de NR…'; 'Loading.settings-reset'='Restaurando los valores predeterminados de NR…'
  'Done.settings'='Configuración de NR cargada.'; 'Done.settings-save'='Configuración de NR guardada.'; 'Done.settings-reset'='Se restauraron los valores predeterminados de NR.'
  'Knob.render_scale'='Escala de renderizado'; 'Knob.min_extent'='Lado mínimo de la red'; 'Knob.profile'='Perfil'; 'Knob.intensity'='Intensidad'
  'Knob.detail_strength'='Fuerza del detalle'; 'Knob.colour_strength'='Fuerza del color'; 'Knob.temporal'='Historial temporal'
  'Knob.hold'='Mantener píxeles sin cambios'; 'Knob.release'='Liberar píxeles en movimiento'; 'Knob.cut_limit'='Umbral de cambio de escena'
  'Hint.render_scale'='Fracción de cada dimensión que procesa la red. Menos es más barato, con detalle más grueso; el relleno mínimo puede limitar la reducción.'
  'Hint.min_extent'='Lado mínimo de la red con relleno. 320 coincide con NVIDIA; 128 cuesta menos en fotogramas pequeños y cambia el contexto reflejado alrededor.'
  'Hint.profile'='Estándar añade textura; natural y cinematográfico conservan mejor las luces; Hogwarts Legacy es el ajuste de ese juego de NVIDIA y sus desarrolladores: más suave, y aún más en las caras.'
  'Hint.intensity'='Fuerza de la mezcla: 0 deja la imagen del juego, 1 usa el resultado del modelo y más de 1 exagera el cambio (NVIDIA se detiene en 1).'
  'Hint.detail_strength'='Fuerza del detalle fino. Cero deja solo los cambios generales de tono; más de 1 añade más nitidez.'
  'Hint.colour_strength'='Fuerza de los cambios de tono y color. Los valores altos pueden bajar la saturación; cero conserva el tono del juego.'
  'Hint.temporal'='Cuánto del resultado anterior vuelve a usarse. Cero olvida el historial y procesa cada fotograma por separado.'
  'Hint.hold'='Mantiene el resultado anterior donde los píxeles del juego no cambiaron, lo que reduce el parpadeo en las zonas quietas.'
  'Hint.release'='Cambio de un píxel, en niveles de 255, que libera el historial. 16–24 es un buen punto de partida; cero desactiva esta protección.'
  'Hint.cut_limit'='Cambio medio del fotograma que descarta el historial en un cambio de escena. Menos reacciona antes; 1 nunca corta.'
  'Knob.weights'='Red'; 'Hint.weights'='Qué red ejecuta el demonio. Sin definir, decide la elección de red del instalador: A ejecuta HT, B ejecuta CC small FP8, el modelo rápido de un DLL 310.9.16 o posterior. Nombrar una aquí tiene prioridad y recarga el modelo sin reiniciar el juego; un nombre sin archivo retrocede al que esté.'
  Uninstall='Quitar NR'; 'Loading.uninstall'='Quitando NR del juego…'; 'Done.uninstall'='NR quitado. La carpeta del juego está como antes de la instalación.'
  'Done.uninstall-steam'='Se restauraron las opciones de inicio de Steam y se quitó NR. La carpeta del juego está como antes de la instalación.'
  UninstallConfirm='¿Quitar NR de este juego? El instalador borra la carpeta dlss-nr y los archivos que puso junto al juego, y devuelve los archivos del juego que guardó aparte. Si Steam todavía inicia el juego con las opciones de un instalador anterior, primero se restauran, y Steam se reinicia. Sus pesos y su configuración se quedan en la carpeta de DLSS-NR.'
  'Profile.standard'='Estándar'; 'Profile.natural'='Natural'; 'Profile.cinematic'='Cinematográfico'; 'Profile.hogwarts'='Hogwarts Legacy'
  'Choice.weights.ht'='A: HT, el modelo que reproduce el proyecto'; 'Choice.weights.cc_small_fp8'='B: CC small FP8, el modelo rápido'
 }
 zh=@{
   Title='DLSS-NR — 安装与启动'; LanguageTip='更改安装程序语言。'
   Subtitle='在 Intel Xe2 上安装并试运行'; FilesHeading='2. 你的 NVIDIA DLL'
   UpdateNr='更新 NR'; 'Badge.update'='NR 需要更新'; 'Old.unknown'='版本未知'
   'Tip.update'='此游戏中的 NR 来自另一个版本（{0}）：请选择该游戏并点击“更新 NR”。'
   'ApiNote.update'='此游戏中的 NR 来自另一个版本（{0}）：“更新 NR”会放入本版本的文件。'
   'Confirm.install'='要将 NR 安装到 {0} 吗？'; 'Confirm.update'='要更新 {0} 中的 NR 吗？'; 'Confirm.way'='NR 的接入方式：{0}。'
   'Confirm.folder'='NR 的文件会放到 {0}。'; 'Confirm.aside'='会被暂时移开、并由“移除 NR”放回：{0}。'
   'Confirm.nothing'='不会替换游戏自身的任何文件。'
   InstallCancelled='没有安装任何内容。'
   'Warn.nr_update'='此游戏中的 NR 来自另一个版本（{0}）：安装会放入本版本的文件。'
   'Warn.anticheat'='游戏带有 {0}：联网游戏时它可能会阻止 NR 或标记账号。请离线使用 NR。'
   GameHeading='1. 选择游戏'; LibraryMode='我的游戏'; ManualMode='手动选择 .exe'
   SearchHint='搜索游戏'; SourceAll='全部平台'; OnlyNr='只显示 NR 可用的游戏'; RefreshGames='重新查找'
   RefreshGamesTip='重新查找游戏，并重新读取它们的文件。'; OnlyNrTip='隐藏 NR 无法接入的游戏。'
   'Library.loading'='正在查找你的游戏…'
   'Library.found'='共 {0} 个游戏，NR 可用于其中 {1} 个。选择一个，安装程序会填好其余内容。'
   'Library.none'='没有找到游戏。请用“手动选择 .exe”选择游戏程序。'
   'Library.failed'='无法查找游戏：{0}'
   'Library.python'='游戏列表需要 Python：请在下方选择。'
   'Way.d3d12.xess'='NR：DirectX 12，位于游戏的 XeSS 之前'; 'Way.d3d12.fsr31'='NR：DirectX 12，位于游戏的 FSR 3.1 之前'
   'Way.d3d12.optiscaler'='NR：DirectX 12，位于 OptiScaler 的超分之前'; 'Way.d3d12.optiscaler_plugin'='NR：DirectX 12，OptiScaler 插件'; 'Way.dxvk'='NR：通过 DXVK 使用 {0}'; 'Way.vulkan'='NR：Vulkan'
   'Reason.opengl'='NR 无法在此运行：游戏使用 OpenGL 绘制。'
   'Reason.dx12_without_upscaler'='DirectX 12 但没有 XeSS 或 FSR 3.1：NR 需要游戏带有其中之一，或使用 OptiScaler。'
   'Reason.unknown'='在游戏文件中没有找到图形 API。'
   'Reason.no_exe'='没有找到游戏程序：请用“手动选择 .exe”选择。'
   'Badge.installed'='已安装 NR'; 'Badge.anticheat'='反作弊'; 'Source.other'='其他'
   AnticheatTip='游戏的反作弊可能会阻止 NR，或在联网游戏中标记账号：请离线使用 NR。'
   'ApiNote.d3d12.xess'='NR 位于游戏的 XeSS 之前：请在游戏的图形选项中开启 XeSS。'
   'ApiNote.d3d12.fsr31'='NR 位于游戏的 FSR 3.1 之前：请在游戏的图形选项中开启 FSR。'
   'ApiNote.d3d12.optiscaler'='NR 位于 OptiScaler 的超分之前：请在此游戏中保留 OptiScaler 的设置。'
   'ApiNote.d3d12.optiscaler_plugin'='NR 会作为 OptiScaler 插件安装：请在 OptiScaler 菜单（Insert）中选择“NR + XeSS”或“NR + FSR”，并在其 NR 标签页中调整设置。'
   'ApiNote.dxvk'='游戏必须以 {0} 运行：如果游戏选项提供其他 API，请选择 {0}。'
   'ApiNote.vulkan'='游戏必须以 Vulkan 运行：如果游戏选项提供其他 API，请选择 Vulkan。'
   'ApiNote.none'='在游戏文件中没有找到这个 API。'
   'ApiNote.protected'='Xbox 应用锁定了此游戏的程序，因此安装程序改为读取游戏文件夹。请从 Xbox 应用启动游戏。'
   DllLabel='你的 NVIDIA DLL'; GameLabel='游戏程序'; PythonLabel='64 位 Python'; Browse='浏览…'
   DllTip='选择你自己的 nvngx_dlssnr.dll。该文件不随安装包提供，也不会被下载。'
   GameTip='游戏的 .exe，64 位或 32 位均可。对于 DirectX 8–11，安装程序会同时放入 DXVK。'
   PythonTip='请选择原生 64 位 Windows Python，而不是 MinGW/MSYS2 的解释器。'
   FindPython='查找 Python'; GetPython='Python 官网'
   PythonHint='此版本自带 Python（python 文件夹），会自动选用。只有在需要时才选择其他 64 位 Windows Python。'
   ConnectHeading='3. 将 NR 连接到游戏'; ApiLabel='图形 API'; ApiVulkan='Vulkan'; ApiDxvk='DirectX 8–11（安装程序会添加 DXVK）'; ApiD3d12='DirectX 12（带 XeSS、FSR 3.1 或 OptiScaler 的游戏）'
   LaunchOptions='启动选项'
   ArgsLabel='游戏参数（可选）'; ArgsTip='普通的游戏参数；此处不执行 shell 命令。'
   Fossilize='针对 NR 的 Steam 着色器缓存规避方案'
   FossilizeTip='安装 NR 会在本游戏中关闭 Steam 的 Fossilize 层。Steam 覆盖界面仍然可用。'
   FirstTestHint='首次测试建议从 1280×720 开始；网络默认以 0.4 渲染比例运行（在 Arc B 系列与酷睿 Ultra 上，可在“NR 控制”中开启 OpenCL Xe2 以获得更高帧率）。安装程序会把它的 vulkan-1.dll 放到游戏旁（DirectX 8–11 还会放入 DXVK），并备份被替换的文件；对于 DirectX 12，它会把 libxess.dll 放在 XeSS 前面，或把 amd_fidelityfx_dx12.dll 放在 FSR 3.1 前面（请在游戏中启用对应超分辨率）。移除 NR 会还原一切。像平常一样启动游戏即可。'
   Check='检查'; Dependencies='准备 Python'; Install='安装 NR'; CompareHeading='4. 启动并对比'
   Launch='启动游戏'; Enable='启用 NR'; Disable='禁用 NR'
   EffectOn='效果已启用'; EffectOff='效果已禁用'
   RuntimeInitial='游戏尚未测试。启用 NR 后，请等待处理完成的帧。'
   FpsHint='NR 会处理每一帧，可能明显降低 FPS。请在效果启用与禁用时对比同一场景。'
   Report='保存报告'; CheckDetails='检查详情'; ChooseFiles='请选择你的游戏和 DLL。'
   PythonMissing='未找到 Python。请安装 Windows x64 版 Python 或选择 python.exe。'
   ActionFailed='操作无法完成。'; NoResult='操作结束了，但没有结果。请打开详情。'
   ResultMissing='没有产生结果。'; FixChecks='请修正报告中指出的问题。请打开检查详情。'
   StatusUnavailable='当前无法获取状态。已保留上一次已知的效果状态。'
   Network='网络：{0}×{1}。'; Frames='帧数'; TailFrames='日志最新段落中的帧数'
   Processing='游戏正在处理。{0}：{1}；已拒绝：{2}。{3}'
   Historical='日志中包含 {0} 个已处理帧；已拒绝：{1}。目前尚未确认有新的帧。'
   WaitingFrames='尚未有新的已处理帧。请进入游戏场景并启用 NR。'
   BusyClose='请等待当前操作完成。'
   PickDll='你的 nvngx_dlssnr.dll'; PickGame='游戏程序'; PickPython='64 位 Windows Python'
   DllFilter='NVIDIA DLSS-NR DLL|nvngx_dlssnr.dll|DLL 文件|*.dll'; GameFilter='游戏程序|*.exe'
   PythonFilter='Python 解释器|python.exe;python3.exe|可执行文件|*.exe'; ReportFilter='JSON 报告|*.json'
   ReportTitle='保存诊断报告'
   AboutTab='关于'; AboutVersion='版本 {0} · 构建 {1}'; AboutVersionDev='开发构建，版本 {0}'
   AboutText='在 Intel Xe2 GPU 上运行 NVIDIA 的 DLSS 5 神经渲染网络：支持 Vulkan 游戏，通过 DXVK 支持 DirectX 8–11 游戏，并通过游戏自带的 XeSS 或 FSR 3.1 支持 DirectX 12 游戏。这是一个独立项目，与 NVIDIA 和 Intel 无关。不包含 NVIDIA 的 DLL 及其权重：安装程序会从您自己的副本中提取。'
   OpenRepository='GitHub 页面'; OpenReleases='所有版本'; OpenIssues='报告问题'
   UpdatesHeading='更新'; CheckUpdates='立即检查'; OpenUpdate='打开版本页面'
   UpdateAtStart='安装程序启动时检查新版本'
   UpdateNote='安装程序最多每天向 GitHub 查询一次最新版本，不发送其他任何内容。它不会下载任何东西：如需更新，请先在此处移除 NR，再把新的 ZIP 解压到单独的文件夹并从中安装。'
   UpdateNotChecked='尚未检查。'; UpdateChecking='正在检查 GitHub…'; UpdateCurrent='这是最新版本（{0}）。'
   UpdateAvailable='有新版本 {0} 可用；当前为 {1}。'; UpdateFailed='无法连接 GitHub：{0}'
   UpdateUnknown='没有可比较的版本：这不是发布版本。'; UpdateOff='启动时检查已关闭。'
   UpdateBanner='新版本 {0} 可用'
   CreditsHeading='致谢与许可'
   CreditsText='DLSS-NR on Intel：uzbekunknown 及贡献者，采用 Apache 2.0 许可证。游戏内面板：Paimonshen。网络结构遵循 iamwavecut 的 MLX-DLSS（Apache 2.0）。DXVK：Philip Rebohle 及贡献者（zlib）。Dear ImGui：Omar Cornut（MIT）。DLSS 与 nvngx_dlssnr.dll 属于 NVIDIA，XeSS 属于 Intel，FSR 属于 AMD。所有声明见本版本的 LICENSE、NOTICE 文件及 licenses 文件夹。'
   'Loading.discover'='正在准备安装程序…'; 'Loading.check'='正在检查文件和依赖…'
   'Loading.dependencies'='正在准备本地 Python…'; 'Loading.install'='正在解出权重并安装 NR…'
   'Loading.launch'='正在启动游戏…'
   'Loading.on'='正在启用 NR…'; 'Loading.off'='正在禁用 NR…'
   'Loading.report'='正在保存报告…'; 'Loading.save'='正在保存设置…'
   'Done.discover'='已就绪。请选择你的游戏和 DLL。'; 'Done.check'='检查通过。可以安装 NR 了。'
   'Done.dependencies'='Python 已就绪。现在可以安装 NR。'; 'Done.install'='NR 已安装。像平常一样启动游戏，或使用“启动游戏”。'
   'Done.launch'='已请求启动。请进入游戏场景。'; 'Done.install-steam'='已恢复此前安装留下的 Steam 启动选项，并装好了 NR。像平常一样启动游戏即可。'
   'Done.on'='NR 已启用。请等待前几个处理完成的帧。'
   'Done.off'='NR 已禁用。'; 'Done.report'='报告已保存。'; 'Done.save'='设置已保存。'
   SetupTab='安装'; ControlsTab='NR 控制'; ControlsHeading='实时 NR 控制'
   ControlsHint='调整完成后会自动保存。守护进程会在帧之间读取，无需重启游戏。请求的比例与实际补齐的网络尺寸可能不同。'
   ResetSettings='全部重置'; DefaultKnob='默认'; MoreSettings='更多设置'; ThemeTip='浅色或深色主题'
   SettingsLoading='正在加载 NR 设置…'; SettingsReady='当前设置已加载。'; SettingsUnsaved='有更改等待保存…'
   SettingsSaved='已保存。在下一个处理帧上生效。'; SettingsFailed='设置无法保存。请查看“安装 → 检查详情”。'
   UnsavedClose='有部分 NR 更改尚未保存。关闭并放弃这些更改吗？'
   InvalidSetting='请输入支持范围内的有限数值。'; FrameReadout='上一个神经帧：输出 {0}×{1}；网络 {3}×{4}；处理 {2} 毫秒。这不是游戏 FPS。'
   FrameReadoutDX12='NR 输入 {0}×{1} · 网络 {2}×{3} · 等待输入帧 {4} 毫秒 · NR 处理 {5} 毫秒'
   PackagesLater='Python 可用。安装 NR 会向独立的 Python 添加 numpy 和 safetensors。'
   GameWithoutNr='游戏正在没有 NR 的情况下运行。请重启它；如果 NR 仍未出现，请用“启动游戏”启动。'
   GameElevated='游戏以管理员身份运行，此时 Windows 的 Vulkan 加载器会忽略 NR 的位置，因此 NR 无法接入。请关闭游戏，以非管理员身份重新启动，Steam 或启动它的启动器也要如此。'
   GameElevatedUacOff='由于 UAC 已关闭，游戏以管理员身份运行，此时 Windows 的 Vulkan 加载器会忽略 NR 的位置，因此 NR 无法接入。NR 需要 UAC 开启，即 Windows 的默认状态。'
   'Warn.vulkan_executable'='{0} 本身不加载 Vulkan 加载器，NR 只能接入此处选择的 .exe。如果游戏是在另一个 .exe 中以 Vulkan 绘制的，请改选那个。'
   'Warn.vulkan_executable_other'='{0} 本身不加载 Vulkan 加载器，NR 只能接入此处选择的 .exe。它旁边的 {1} 会：如果游戏是以 Vulkan 在那里绘制的，请改选它。'
   'Warn.window_elevated'='本窗口以管理员身份运行，用“启动游戏”启动的游戏也会如此：NR 无法接入以管理员身份运行的游戏。请以非管理员身份启动游戏，以及启动它的 Steam 或启动器。'
   'Warn.uac_off'='UAC 已关闭，Windows 会以管理员身份运行每个程序，NR 无法接入这样运行的游戏。NR 需要 UAC 开启，即 Windows 的默认状态。'
   'Warn.optiscaler_custom'='OptiScaler 的自定义超分辨率技术 {0}（位于 {1}）：只要 OptiScaler 用它进行超分辨率，NR 就在它之后运行。'
   'Warn.optiscaler_plugin'='OptiScaler 插件位于 {0}：请在 OptiScaler 菜单（Insert）中选择“NR + XeSS”或“NR + FSR”，并在其 NR 标签页中调整设置。'
   SpeedTest='速度测试'; SpeedTestTip='在有游戏之前，单独在这块 GPU 上测量 NR，覆盖四种窗口尺寸，网络 A 以及此版本带有的网络 B：这里能达到的最好水平。保存报告会带上该结果。'
   'Loading.speedtest'='正在这块 GPU 上无游戏地测量 NR…'; 'Done.speedtest'='速度测试已保存；保存报告会带上它。'
   SpeedHead='本机（{0}）上网络本身的每帧耗时：'; SpeedScale='渲染比例 {0}：{1}'
   SpeedCase='{0}×{1} {2} 毫秒（最高 {3} fps）'
   SpeedNote='从游戏取每一帧再交回去也要花时间，而且游戏在同一块 GPU 上绘制：在游戏中的帧率会低于这些数字。'
   PacingHeading='帧节奏'; PacingNote='在游戏下次启动时生效。'
  CounterLabel='帧率显示'; CounterTL='左上角'; CounterTR='右上角'; CounterBL='左下角'; CounterBR='右下角'; CounterCheck='在角落中显示'; CounterNote='每秒帧数一行，绘制在所选的角落上。取消勾选则仅面板中显示。';
  GraphsCheck='角落中也显示曲线'; GraphsLabel='帧时间曲线'
  GraphsNote='帧率计数器下方的两条曲线：帧与帧之间的毫秒数，以及网络自身的时间。面板内始终绘制；此项决定角落浮窗是否也绘制。'
   AsyncMode='异步：网络在游戏绘制下一帧时工作'
   AsyncModeTip='每秒帧数更多，而屏幕上显示的比处理结果落后一帧。'
   GpuImagePath='帧保留在 GPU 上'
   GpuImagePathTip='帧保留在 GPU 上，从捕获到屏幕都不经过 CPU 拷贝。需要游戏与网络在同一块 Arc 上，且游戏使用 Vulkan 1.1 或更高版本（DirectX 游戏经 DXVK 即属于此）。如果不能如此，NR 会走常规路径，保存报告会说明原因。'
   ChangeMetric='统计 NR 对每帧的改变量'
   ChangeMetricTip='在守护进程日志中写入 NR 对每帧的改变量，用于报告和调校。在 1280x720 下每帧约耗 0.3 毫秒，在 1920x1080 下约 1 至 1.5 毫秒，因此仅在收集数据时开启。'
   BackendLabel='计算后端'
   BackendVulkan='Vulkan（默认，支持所有 Intel GPU）'
   BackendOpencl='OpenCL Xe2 — 精确（Arc B 系列与酷睿 Ultra）'
   BackendOpenclFast='OpenCL Xe2 — 快速、较低精度（Arc B / 酷睿 Ultra）'
   BackendTip='运行神经网络的计算后端。Vulkan 适用于所有受支持的 GPU。OpenCL Xe2（2D-Block-IO + DPAS）在 Arc B 系列与酷睿 Ultra 上更快，若不支持会自动回退到 Vulkan：“精确”模式与 Vulkan 按位一致；“快速”模式跳过中间 E4M3 量化以换取更高速度、略微降低精度。下次启动游戏时生效。'
   'SpeedBackend.vulkan'='Vulkan'; 'SpeedBackend.opencl'='OpenCL Xe2'; 'SpeedBackend.opencl-fast'='OpenCL Xe2 快速'
   GpuImageNote='在下次游戏启动时生效。异步模式或非每帧处理会在该模式下跳过效果。'
   EditCache='更快（实验性）：网络隔帧处理（DirectX 12）'
   EditCacheTip='网络每隔一帧处理一次，其改动沿游戏的运动带到中间那一帧，游戏因此更快。镜头快速转动时网络每帧都处理。细节处可能有轻微的闪动。'
   EditCacheNote='立即生效，游戏运行时也是如此。仅适用于 DirectX 12 游戏。'
   EditCacheFade='平滑过渡网络的每个新结果（更平滑，但更慢）'
   EditCacheFadeTip='网络隔帧处理时，每个新结果会在到下一个结果之前的几帧内逐渐过渡，而不是立即替换上一个结果。细节闪动更少，但大部分提速会失去。'
   Dx12Async='异步低延迟（DirectX 12）'
   Dx12AsyncTip='在不每帧阻塞游戏 GPU 队列的情况下运行 NR，利用运动矢量重投影最新完成的结果并释放遮挡。帧率更高、延迟更低；与隔帧加速互斥。'
   Dx12AsyncLagLabel='异步最大延迟'
   Dx12AsyncLagTip='等待一次守护进程响应前的最大在途帧数。值越小结果越新；“不限制”在 GPU 满载时可能导致 NR 饥饿。'
   Dx12AsyncLag1='1 帧（最新）'; Dx12AsyncLag2='2 帧（均衡）'; Dx12AsyncLag3='3 帧（更快）'; Dx12AsyncLag4='4 帧'; Dx12AsyncLag0='不限制（0）'
   Dx12AsyncNote='仅适用于 DirectX 12 游戏。启用时会自动提高守护进程队列优先级。'
   Dx12Inproc='在游戏进程内运行 NR（DirectX 12）'
   Dx12InprocTip='网络在游戏自身的进程中运行；关闭后，则在旁边的 nr_daemon.exe 中运行。画面相同，速度也基本相同。在游戏进程内，NR 启动稍快，其 600–800 MB 内存计入游戏。如果游戏崩溃或 NR 失效，请换另一种方式试试。'
   PresetHeading='网络'; PresetA='A：NR 一直运行的模型'; PresetB='B：nvngx_dlssnr.dll 310.9.16 中的更快模型'
   PresetTip='nvngx_dlssnr.dll 310.9.16 携带两个网络：A，NR 一直运行的模型；B，NVIDIA 后来加入的更小网络，在这块 GPU 上耗时约为 A 的一半。「安装 NR」会把 B 从该 DLL 中提取出来，与 A 并存。'
   PresetNote='B 需要 310.9.16 或更新版的 nvngx_dlssnr.dll，在「安装」页选择，按「安装 NR」时生效。在游戏下次启动时生效；正在运行的 DirectX 12 游戏会立即生效。'
   'Loading.preset'='正在保存网络…'; 'Done.preset'='网络已保存；在游戏下次启动时生效。'
   'Done.preset-later'='网络已保存；安装 NR 会把它交给游戏。'
   SpeedPreset='{0}, 网络 {1}'
   'Warn.preset_b_extraction'='NR 已按网络 A 安装：无法从 nvngx_dlssnr.dll {0} 提取网络 B。提取器的输出在「检查详情」和「保存报告」里。'
   EveryLabel='网络运行于'; EveryTip='其间各帧重复上一次结果：游戏跑得更快，画面只在网络出帧时变化。'
   Every1='每帧'; Every2='每 2 帧'; Every3='每 3 帧'; Every4='每 4 帧'
   'Loading.pacing'='正在保存帧节奏…'; 'Done.pacing'='帧节奏已保存；在游戏下次启动时生效。'
   'Done.pacing-later'='帧节奏已保存；安装 NR 会把它交给游戏。'
   'Loading.settings'='正在加载 NR 设置…'; 'Loading.settings-save'='正在保存 NR 控制…'; 'Loading.settings-reset'='正在恢复 NR 默认值…'
   'Done.settings'='NR 设置已加载。'; 'Done.settings-save'='NR 设置已保存。'; 'Done.settings-reset'='NR 默认值已恢复。'
   'Knob.render_scale'='渲染比例'; 'Knob.min_extent'='最小网络边长'; 'Knob.profile'='配置风格'; 'Knob.intensity'='强度'
   'Knob.detail_strength'='细节强度'; 'Knob.colour_strength'='色彩强度'; 'Knob.temporal'='时域历史'
   'Knob.hold'='保持未变像素'; 'Knob.release'='释放运动像素'; 'Knob.cut_limit'='转场阈值'
   'Hint.render_scale'='网络处理的每个维度的比例。越低越省，细节也更粗；最小补齐可能限制降低幅度。'
   'Hint.min_extent'='补齐后的最小网络边长。320 与原厂一致；128 对小帧更省，但会改变周围镜像的上下文。'
   'Hint.profile'='标准增加纹理；自然与电影保留更多高光；《霍格沃茨之遗》是 NVIDIA 与该游戏开发者调校的设置：更温和，面部更温和。'
   'Hint.intensity'='混合强度：0 保留游戏画面，1 使用模型结果，大于 1 会夸大变化（NVIDIA 的上限为 1）。'
   'Hint.detail_strength'='细节强度。零只保留大体的色调变化；大于 1 增加更多锐化。'
   'Hint.colour_strength'='色调与色彩变化的强度。更高会降低饱和度；零保留游戏色调。'
   'Hint.temporal'='回馈多少上一次的输出。零则忘记历史，逐帧独立绘制。'
   'Hint.hold'='在游戏像素未变处保留上一次结果，减少静止区域的闪烁。'
   'Hint.release'='以 255 级表示的像素变化量，达到则释放历史。16–24 是有用的起始范围；零则关闭该保护。'
   'Hint.cut_limit'='平均帧变化量，达到则因转场丢弃历史。越低反应越快；1 从不切换。'
   'Knob.weights'='网络'; 'Hint.weights'='守护进程运行哪个网络。未设置时由安装器的网络选择决定：A 运行 HT，B 运行 CC small FP8——310.9.16 或更新 DLL 里的更快模型。在此命名则覆盖安装器的选择，且不重启游戏即可换模型；名字没有对应文件时回退到已有的那个。'
   Uninstall='移除 NR'; 'Loading.uninstall'='正在从游戏移除 NR…'; 'Done.uninstall'='NR 已移除。游戏文件夹恢复如初。'
   'Done.uninstall-steam'='Steam 启动选项已恢复，NR 已移除。游戏文件夹恢复如初。'
   UninstallConfirm='要从本游戏移除 NR 吗？安装程序会删除 dlss-nr 文件夹和它放到游戏旁的文件，并还原它收起来的游戏文件。如果 Steam 仍通过此前安装的启动选项启动游戏，它们会先被恢复，然后 Steam 重启。你的权重和设置保留在 DLSS-NR 文件夹中。'
   'Profile.standard'='标准'; 'Profile.natural'='自然'; 'Profile.cinematic'='电影'; 'Profile.hogwarts'='霍格沃茨之遗'
   'Choice.weights.ht'='A：HT（本项目复现的模型）'; 'Choice.weights.cc_small_fp8'='B：CC small FP8（更快的模型）'
  }
}
$script:TextBindings=@{
 Subtitle='Subtitle'; GameHeading='GameHeading'; SearchHint='SearchHint'; FilesHeading='FilesHeading'; DllLabel='DllLabel'; GameLabel='GameLabel'; PythonLabel='PythonLabel'
 ConnectHeading='ConnectHeading'; ApiLabel='ApiLabel'
 ArgsLabel='ArgsLabel'; FirstTestHint='FirstTestHint'; CompareHeading='CompareHeading'
 FpsHint='FpsHint'; ControlsHeading='ControlsHeading'
 PacingHeading='PacingHeading'; EveryLabel='EveryLabel'; BackendLabel='BackendLabel'; PacingNote='PacingNote'; GpuImageNote='GpuImageNote'; CounterLabel='CounterLabel'; CounterNote='CounterNote'; GraphsLabel='GraphsLabel'; GraphsNote='GraphsNote'
 EditCacheNote='EditCacheNote'; Dx12AsyncLagLabel='Dx12AsyncLagLabel'; Dx12AsyncNote='Dx12AsyncNote'
 PresetHeading='PresetHeading'; PresetNote='PresetNote'
 AboutText='AboutText'; UpdatesHeading='UpdatesHeading'; UpdateNote='UpdateNote'; CreditsHeading='CreditsHeading'; CreditsText='CreditsText'
}
$script:ContentBindings=@{
 LibraryMode='LibraryMode'; ManualMode='ManualMode'; OnlyNr='OnlyNr'; RefreshGames='RefreshGames'
 BrowseDll='Browse'; BrowseGame='Browse'; BrowsePython='Browse'; FindPython='FindPython'; GetPython='GetPython'
 ApiVulkan='ApiVulkan'; ApiDxvk='ApiDxvk'; ApiD3d12='ApiD3d12'; Fossilize='Fossilize'
 Check='Check'; Dependencies='Dependencies'; Install='Install'; Uninstall='Uninstall'; Launch='Launch'
 Report='Report'; ControlsLaunch='Launch'; ResetSettings='ResetSettings'; SpeedTest='SpeedTest'
 AsyncMode='AsyncMode'; GpuImagePath='GpuImagePath'; ChangeMetric='ChangeMetric'; BackendVulkan='BackendVulkan'; BackendOpencl='BackendOpencl'; BackendOpenclFast='BackendOpenclFast'; Every1='Every1'; Every2='Every2'; Every3='Every3'; Every4='Every4'
 CounterCheck='CounterCheck'; GraphsCheck='GraphsCheck'; CounterTL='CounterTL'; CounterTR='CounterTR'; CounterBL='CounterBL'; CounterBR='CounterBR'
 EditCache='EditCache'; EditCacheFade='EditCacheFade'
 Dx12Inproc='Dx12Inproc'; Dx12Async='Dx12Async'; Dx12AsyncLag1='Dx12AsyncLag1'; Dx12AsyncLag2='Dx12AsyncLag2'; Dx12AsyncLag3='Dx12AsyncLag3'; Dx12AsyncLag4='Dx12AsyncLag4'; Dx12AsyncLag0='Dx12AsyncLag0'
 PresetA='PresetA'; PresetB='PresetB'
 OpenRepository='OpenRepository'; OpenReleases='OpenReleases'; OpenIssues='OpenIssues'; CheckUpdates='CheckUpdates'
 OpenUpdate='OpenUpdate'; UpdateAtStart='UpdateAtStart'
}
$script:HeaderBindings=@{LaunchOptions='LaunchOptions'; CheckDetails='CheckDetails';SetupTab='SetupTab';ControlsTab='ControlsTab';MoreSettings='MoreSettings';AboutTab='AboutTab'}
$script:TipBindings=@{RefreshGames='RefreshGamesTip'; OnlyNr='OnlyNrTip'; DllPath='DllTip'; GamePath='GameTip'; PythonPath='PythonTip'; GameArgs='ArgsTip'; Fossilize='FossilizeTip'; Language='LanguageTip'
 PythonLabel='PythonHint'; ControlsHeading='ControlsHint'; Theme='ThemeTip'; SpeedTest='SpeedTestTip'
 AsyncMode='AsyncModeTip'; GpuImagePath='GpuImagePathTip'; ChangeMetric='ChangeMetricTip'; BackendLabel='BackendTip'; BackendChoice='BackendTip'; EveryLabel='EveryTip'; EveryFrame='EveryTip'
 EditCache='EditCacheTip'; EditCacheFade='EditCacheFadeTip'
 Dx12Inproc='Dx12InprocTip'; Dx12Async='Dx12AsyncTip'; Dx12AsyncLagLabel='Dx12AsyncLagTip'; Dx12AsyncLag='Dx12AsyncLagTip'
 PresetChoice='PresetTip'}
function T([string]$Key) {
    if(-not $script:Strings[$script:Language].ContainsKey($Key)) { throw "Missing translation: $Key" }
    return [string]$script:Strings[$script:Language][$Key]
}
# The label of one value of a `choice` knob. A choice knob's values are not always profiles: the
# weight model's are `ht` and `cc_small_fp8`, so the general key is `Choice.<knob>.<value>` and
# `Profile.<value>` stays what `profile` reads. A value with neither key is shown as it is spelled,
# because a missing translation throws above and a settings page that will not open is worse than a
# row that says `ht`.
function ChoiceLabel([string]$Name,[string]$Value) {
    $key='Choice.'+$Name+'.'+$Value
    if($script:Strings[$script:Language].ContainsKey($key)) { return [string]$script:Strings[$script:Language][$key] }
    $key='Profile.'+$Value
    if($script:Strings[$script:Language].ContainsKey($key)) { return [string]$script:Strings[$script:Language][$key] }
    return $Value
}
function Set-Progress([string]$Key) {
    $script:ProgressKey=$Key
    $script:Ui.Progress.Text=T $Key
}
function Set-RuntimeText([string]$Key,[object[]]$Values=@()) {
    $script:RuntimeKey=$Key
    $script:RuntimeValues=$Values
    $script:Ui.RuntimeState.Text=[string]::Format((T $Key),$Values)
    $script:Ui.ControlsRuntimeState.Text=$script:Ui.RuntimeState.Text
}
function Set-SettingsState([string]$Key) {
    $script:SettingsStateKey=$Key
    $script:Ui.SettingsState.Text=T $Key
}
function Format-KnobValue($Value) {
    if($Value -is [string]) { return $Value }
    return ([double]$Value).ToString('0.####',[Globalization.CultureInfo]::InvariantCulture)
}
function Set-KnobDisplay([string]$Name,$Value) {
    $row=$script:KnobUi[$Name]
    $wasLoading=$script:LoadingSettings; $script:LoadingSettings=$true
    try {
        $row.Value=$Value
        if($row.Choice) {
            foreach($item in $row.Choice.Items) { if([string]$item.Tag -eq [string]$Value) { $row.Choice.SelectedItem=$item; break } }
        } else {
            $row.Input.Text=Format-KnobValue $Value
            $row.Input.SetResourceReference([Windows.Controls.Control]::BorderBrushProperty,'FieldBorder')
            $row.Slider.Value=[Math]::Min([Math]::Max([double]$Value,[double]$row.Model.low),[double]$row.Model.high)
        }
    } finally { $script:LoadingSettings=$wasLoading }
}
function Change-Knob([string]$Name,$Value) {
    if($script:LoadingSettings) { return }
    $row=$script:KnobUi[$Name]
    if($row.Model.kind -eq 'number') { $Value=[Math]::Round([double]$Value,4) }
    if($null -ne $row.Value -and (Format-KnobValue $row.Value) -eq (Format-KnobValue $Value)) { Set-KnobDisplay $Name $Value; return }
    Set-KnobDisplay $Name $Value
    $script:PendingSettings[$Name]=$Value
    $script:SettingsDue=[DateTime]::UtcNow.AddMilliseconds(450)
    Set-SettingsState 'SettingsUnsaved'
}
function Commit-KnobInput($InputControl) {
    if($script:LoadingSettings) { return }
    $name=[string]$InputControl.Tag; $row=$script:KnobUi[$name]; $number=0.0
    $valid=[double]::TryParse($InputControl.Text.Trim().Replace(',','.'),[Globalization.NumberStyles]::Float,[Globalization.CultureInfo]::InvariantCulture,[ref]$number)
    if(-not $valid -or [double]::IsNaN($number) -or [double]::IsInfinity($number) -or $number -lt $row.Model.runtime_low -or $number -gt $row.Model.runtime_high) {
        $InputControl.SetResourceReference([Windows.Controls.Control]::BorderBrushProperty,'Bad')
        Set-SettingsState 'InvalidSetting'
        return
    }
    Change-Knob $name $number
}
function Commit-FocusedKnob {
    $focused=[Windows.Input.Keyboard]::FocusedElement
    if($focused -is [Windows.Controls.TextBox] -and $script:KnobUi.ContainsKey([string]$focused.Tag)) { Commit-KnobInput $focused }
}
function Update-KnobLanguage {
    foreach($name in $script:KnobUi.Keys) {
        $row=$script:KnobUi[$name]
        $row.Label.Text=T ('Knob.'+$name)
        # The description once, on the name: it was printed under the slider and was the
        # slider's tooltip as well.
        $row.Label.ToolTip=T ('Hint.'+$name)
        $defaultLabel=$(if($row.Model.kind -eq 'choice'){ChoiceLabel $name ([string]$row.Model.default)}else{Format-KnobValue $row.Model.default})
        $row.Default.ToolTip=(T 'DefaultKnob')+': '+$defaultLabel
        [Windows.Automation.AutomationProperties]::SetName($row.Default,(T 'DefaultKnob')+' '+$defaultLabel)
        if($row.Choice) {
            [Windows.Automation.AutomationProperties]::SetName($row.Choice,(T ('Knob.'+$name)))
            foreach($item in $row.Choice.Items) { $item.Content=ChoiceLabel $name ([string]$item.Tag) }
        } else {
            $row.Input.ToolTip=(T ('Knob.'+$name))+' ['+$row.Model.runtime_low+' – '+$row.Model.runtime_high+']'
            [Windows.Automation.AutomationProperties]::SetName($row.Input,(T ('Knob.'+$name)))
            [Windows.Automation.AutomationProperties]::SetName($row.Slider,(T ('Knob.'+$name)))
        }
    }
}
# The three a first game needs; the other seven wait under More settings.
$script:MainKnobs=@('render_scale','profile','intensity')
function Create-KnobControls($Schema) {
    $script:KnobUi=@{}; $script:Ui.KnobRows.Children.Clear(); $script:Ui.MoreKnobRows.Children.Clear()
    $script:LoadingSettings=$true
    try {
        foreach($model in $Schema.knobs) {
            $name=[string]$model.name
            $grid=[Windows.Controls.Grid]::new(); $grid.Margin=[Windows.Thickness]::new(0,2,0,2)
            foreach($width in @('170','*','62','30')) { $column=[Windows.Controls.ColumnDefinition]::new(); $column.Width=[Windows.GridLengthConverter]::new().ConvertFromString($width); $null=$grid.ColumnDefinitions.Add($column) }
            $label=[Windows.Controls.TextBlock]::new(); $label.VerticalAlignment='Center'; $label.TextTrimming='CharacterEllipsis'; $null=$grid.Children.Add($label)
            $reset=[Windows.Controls.Button]::new(); $reset.Tag=$name; $reset.Style=$script:Window.FindResource('Icon'); $reset.Content=[string][char]0xE7A7; $reset.Margin=[Windows.Thickness]::new(2,0,0,0); [Windows.Controls.Grid]::SetColumn($reset,3); $null=$grid.Children.Add($reset)
            [Windows.Automation.AutomationProperties]::SetAutomationId($reset,'NrReset_'+$name)
            $reset.Add_Click({param($sender,$eventArgs); Reset-NrSettings @([string]$sender.Tag)})
            $row=@{Model=$model;Label=$label;Default=$reset;Input=$null;Slider=$null;Choice=$null}
            if($model.kind -eq 'choice') {
                $choice=[Windows.Controls.ComboBox]::new(); $choice.Tag=$name; $choice.Margin=[Windows.Thickness]::new(8,0,0,0)
                foreach($value in $model.choices) { $item=[Windows.Controls.ComboBoxItem]::new(); $item.Tag=[string]$value; $null=$choice.Items.Add($item) }
                [Windows.Controls.Grid]::SetColumn($choice,1); [Windows.Controls.Grid]::SetColumnSpan($choice,2); $null=$grid.Children.Add($choice); $row.Choice=$choice
                [Windows.Automation.AutomationProperties]::SetAutomationId($choice,'NrChoice_'+$name)
                $choice.Add_SelectionChanged({param($sender,$eventArgs); if($sender.SelectedItem) { Change-Knob ([string]$sender.Tag) ([string]$sender.SelectedItem.Tag) }})
            } else {
                $slider=[Windows.Controls.Slider]::new(); $slider.Tag=$name; $slider.Minimum=[double]$model.low; $slider.Maximum=[double]$model.high; $slider.TickFrequency=[double]$model.step; $slider.SmallChange=[double]$model.step; $slider.LargeChange=[double]$model.step*5; $slider.IsSnapToTickEnabled=$true; $slider.VerticalAlignment='Center'; $slider.Margin=[Windows.Thickness]::new(8,0,10,0)
                [Windows.Controls.Grid]::SetColumn($slider,1); $null=$grid.Children.Add($slider); $row.Slider=$slider
                [Windows.Automation.AutomationProperties]::SetAutomationId($slider,'NrSlider_'+$name)
                $inputBox=[Windows.Controls.TextBox]::new(); $inputBox.Tag=$name; $inputBox.Padding=[Windows.Thickness]::new(4,3,4,3); $inputBox.HorizontalContentAlignment='Right'; [Windows.Controls.Grid]::SetColumn($inputBox,2); $null=$grid.Children.Add($inputBox); $row.Input=$inputBox
                [Windows.Automation.AutomationProperties]::SetAutomationId($inputBox,'NrInput_'+$name)
                $slider.Add_ValueChanged({param($sender,$eventArgs); Change-Knob ([string]$sender.Tag) $sender.Value})
                # A click gives the slider the keyboard, so the arrows move the one just touched.
                $slider.Add_PreviewMouseLeftButtonDown({param($sender,$eventArgs); $null=$sender.Focus()})
                $inputBox.Add_LostKeyboardFocus({param($sender,$eventArgs); Commit-KnobInput $sender})
                $inputBox.Add_KeyDown({param($sender,$eventArgs); if($eventArgs.Key -eq [Windows.Input.Key]::Enter) { Commit-KnobInput $sender; $eventArgs.Handled=$true }})
            }
            $target=$(if($name -in $script:MainKnobs){$script:Ui.KnobRows}else{$script:Ui.MoreKnobRows})
            $null=$target.Children.Add($grid); $script:KnobUi[$name]=$row
        }
        Update-KnobLanguage
    } finally { $script:LoadingSettings=$false }
}
function Apply-NrSettings($Result) {
    if(-not $script:KnobUi.Count) { Create-KnobControls $Result }
    foreach($model in $Result.knobs) {
        $name=[string]$model.name
        if(-not $script:PendingSettings.ContainsKey($name)) { Set-KnobDisplay $name $Result.settings.$name }
    }
    Set-SettingsState $(if($script:PendingSettings.Count){'SettingsUnsaved'}else{'SettingsReady'})
}
function Save-NrSettings {
    if($script:Busy -or -not $script:PendingSettings.Count) { return }
    $patch=@{}; foreach($key in $script:PendingSettings.Keys) { $patch[$key]=$script:PendingSettings[$key] }
    $script:PendingSettings=@{}; $script:SettingsDue=[DateTime]::MaxValue
    Start-Bridge 'settings-save' '' $false @{settings=$patch}
    if($script:Busy) { $script:Busy | Add-Member -NotePropertyName SettingsPatch -NotePropertyValue $patch }
    else { foreach($key in $patch.Keys) { $script:PendingSettings[$key]=$patch[$key] }; Set-SettingsState 'SettingsFailed' }
}
function Reset-NrSettings([string[]]$Names=@()) {
    if($script:Busy) { return }
    if($Names.Count) { foreach($name in $Names) { $script:PendingSettings.Remove($name) } } else { $script:PendingSettings=@{} }
    $resetPayload=$(if($Names.Count){@{reset=@($Names)}}else{$null})
    Start-Bridge 'settings-reset' '' $false $resetPayload
}
function Save-PanelGraphs {
    # The panel's own keys, saved on their own: `Save-NrSettings` returns early when no KNOB is
    # pending, and these are not knobs. Same bridge action, a `panel` block instead of `settings`.
    #
    # **Busy means later, not never.** This used to `return` while an action was running, which
    # threw the edit away silently while the two controls still showed the new value - and the
    # next edit would then save the newer state, so the window and the game's panel could
    # disagree for the rest of the session. `Save-NrSettings` already queues into
    # `PendingSettings` for the same reason; this queues the panel block into its own, and the
    # queued block is sent when the action ends.
    $panel=@{}
    $on=0; if($script:Ui.GraphsCheck.IsChecked) { $on=1 }
    $corner=1; if($script:Ui.CounterCheck.IsChecked) { $corner=[int]$script:Ui.CounterCorner.SelectedItem.Tag }
    $panel['menu_graphs']=$on
    $panel['menu_counter']=$(if($script:Ui.CounterCheck.IsChecked){$corner}else{0})
    if($script:Busy) { $script:PendingPanel=$panel; return }
    $script:PendingPanel=$null
    Start-Bridge 'settings-save' '' $false @{panel=$panel}
}
function Flush-PendingPanel {
    # Sent by whatever ends a busy action, once, and only if a panel edit waited through it.
    if(-not $script:PendingPanel) { return }
    $panel=$script:PendingPanel
    $script:PendingPanel=$null
    if($script:Busy) { $script:PendingPanel=$panel; return }
    Start-Bridge 'settings-save' '' $false @{panel=$panel}
}
function Restore-SettingsFailure($Job) {
    if($Job -and $Job.Action -in @('settings','settings-save','settings-reset')) { Set-SettingsState 'SettingsFailed' }
    if($Job -and $Job.SettingsPatch) {
        foreach($key in $Job.SettingsPatch.Keys) { if(-not $script:PendingSettings.ContainsKey($key)) { $script:PendingSettings[$key]=$Job.SettingsPatch[$key] } }
        $script:SettingsDue=[DateTime]::MaxValue
    }
}
function Set-Language([string]$Language) {
    if(-not $script:Strings.ContainsKey($Language)) { throw 'Unsupported setup language' }
    $script:ChangingLanguage=$true
    try {
        $script:Language=$Language
        # The index, or English when the tag is not in the list.
        #
        # `IndexOf` returns -1 for a language the combo does not offer, and `SelectedIndex = -1`
        # leaves a ComboBox showing NOTHING - the control is blank, which is exactly the reported
        # "the language box shows nothing". It happened because the combo's items were hardcoded in
        # XAML with three entries while the language table had four, so a Chinese system found no
        # `zh` item to select. The list is now built from the table (see below), but the fallback
        # stays: an unsupported language should show English, not an empty box.
        $tags=@($script:Ui.Language.Items | ForEach-Object { [string]$_.Tag })
        $index=[array]::IndexOf($tags, $Language)
        $script:Ui.Language.SelectedIndex=$(if($index -ge 0){$index}else{0})
        # The tooltip is set by the TipBindings loop below, which already names 'Language'.
        $script:Window.Title=T 'Title'
        foreach($name in $script:TextBindings.Keys) { $script:Ui[$name].Text=T $script:TextBindings[$name] }
        foreach($name in $script:ContentBindings.Keys) { $script:Ui[$name].Content=T $script:ContentBindings[$name] }
        foreach($name in $script:HeaderBindings.Keys) { $script:Ui[$name].Header=T $script:HeaderBindings[$name] }
        foreach($name in $script:TipBindings.Keys) { $script:Ui[$name].ToolTip=T $script:TipBindings[$name] }
        Update-KnobLanguage
        Set-SettingsState $script:SettingsStateKey
        Set-Progress $script:ProgressKey
        $runtimeKey=$script:RuntimeKey
        if($script:LastStatus) {
            Show-Status $script:LastStatus
            if($runtimeKey -eq 'StatusUnavailable') { Set-RuntimeText 'StatusUnavailable' }
        } else {
            $script:Ui.EffectState.Text=T 'EffectOff'
            $script:Ui.Toggle.Content=T 'Enable'
            $script:Ui.ControlsToggle.Content=T 'Enable'
            $script:Ui.ControlsEffectState.Text=T 'EffectOff'
            Set-EffectColour $false
            Set-RuntimeText $runtimeKey $script:RuntimeValues
        }
        Show-Speed $script:LastSpeed
        Show-AboutVersion
        Set-UpdateText $script:UpdateKey $script:UpdateValues
        Show-UpdateBanner
        Update-GameLanguage
    } finally { $script:ChangingLanguage=$false }
}

function Quote-Argument([string]$Value) {
    # Windows CreateProcess quoting, not CMD/PowerShell source interpolation.
    return '"' + [regex]::Replace([regex]::Replace($Value, '(\\*)"', '$1$1\"'), '(\\+)$', '$1$1') + '"'
}
function Read-Json([string]$Path) {
    if(Test-Path -LiteralPath $Path) { return ([IO.File]::ReadAllText($Path,[Text.Encoding]::UTF8) | ConvertFrom-Json) }
    return $null
}
function Write-Json([string]$Path, $Value) {
    [IO.File]::WriteAllText($Path, ($Value | ConvertTo-Json -Depth 10), [Text.UTF8Encoding]::new($false))
}
function Profile-FromWindow {
    $dll = $script:Ui.DllPath.Text.Trim()
    return [ordered]@{root=$script:Root; python=$script:Ui.PythonPath.Text.Trim(); game_exe=$script:Ui.GamePath.Text.Trim(); dll=$(if($dll){$dll}else{$null}); api=$(switch($script:Ui.Api.SelectedIndex){ 1 {'dxvk'} 2 {'d3d12'} default {'vulkan'} }); game_args_raw=$script:Ui.GameArgs.Text; disable_fossilize=[bool]$script:Ui.Fossilize.IsChecked
        nr_async=[bool]$script:Ui.AsyncMode.IsChecked; nr_every=[int]$script:Ui.EveryFrame.SelectedItem.Tag;
        gpu_image_path=[bool]$script:Ui.GpuImagePath.IsChecked; preset=[string]$script:Ui.PresetChoice.SelectedItem.Tag;
        change_metric=[bool]$script:Ui.ChangeMetric.IsChecked; compute_backend=[string]$script:Ui.BackendChoice.SelectedItem.Tag;
        menu_graphs=$(if($script:Ui.GraphsCheck.IsChecked){1}else{0}); menu_counter=$(if($script:Ui.CounterCheck.IsChecked){[int]$script:Ui.CounterCorner.SelectedItem.Tag}else{0}); nr_cache=[bool]$script:Ui.EditCache.IsChecked;
        nr_cache_fade=[bool]$script:Ui.EditCacheFade.IsChecked;
        nr_dx12_async=[bool]$script:Ui.Dx12Async.IsChecked; nr_dx12_async_lag=[int]$script:Ui.Dx12AsyncLag.SelectedItem.Tag;
        nr_dx12_inproc=[bool]$script:Ui.Dx12Inproc.IsChecked}
}
function Apply-Profile($Profile) {
    if($null -eq $Profile) { return }
    $script:LastProfile=$Profile
    $script:Ui.PythonPath.Text=[string]$Profile.python
    $script:Ui.GamePath.Text=[string]$Profile.game_exe
    $script:Ui.DllPath.Text=[string]$Profile.dll
    $script:Ui.Api.SelectedIndex=$(switch($Profile.api){ 'dxvk' {1} 'd3d12' {2} default {0} })
    $script:Ui.Fossilize.IsChecked=[bool]$Profile.disable_fossilize
    if($Profile.game_args) { $script:Ui.GameArgs.Text=(@($Profile.game_args | ForEach-Object { Quote-Argument ([string]$_) }) -join ' ') }
    # A profile from before frame pacing has neither: every frame, in step with the game.
    $script:ApplyingProfile=$true
    try {
        $script:Ui.AsyncMode.IsChecked=[bool]$Profile.nr_async
        $script:Ui.GpuImagePath.IsChecked=[bool]$Profile.gpu_image_path
        # A profile from before the checkbox measured nothing.
        $script:Ui.ChangeMetric.IsChecked=[bool]$Profile.change_metric
        $backend=$(if($Profile.PSObject.Properties.Name -contains 'compute_backend' -and $Profile.compute_backend){[string]$Profile.compute_backend}elseif([bool]$Profile.opencl_xe2){'opencl'}else{'vulkan'})
        $script:Ui.BackendChoice.SelectedItem=$(switch($backend){ 'opencl' {$script:Ui.BackendOpencl} 'opencl-fast' {$script:Ui.BackendOpenclFast} default {$script:Ui.BackendVulkan} })
        # A profile from before the graphs ran them, as the corner does by default - and one
        # from before the counter's place existed leaves it in the panel, 0, which is what the
        # XAML starts at and what the panel does with a missing key. Said either way rather than
        # only when present, so a profile applied after one that had a corner goes back to 0.
        $script:Ui.GraphsCheck.IsChecked = $(if($Profile.PSObject.Properties.Name -contains 'menu_graphs') { [int]$Profile.menu_graphs -ne 0 } else { $true })
        $c = $(if($Profile.PSObject.Properties.Name -contains 'menu_counter') { [int]$Profile.menu_counter } else { 0 })
        $script:Ui.CounterCheck.IsChecked = $c -ne 0
        $script:Ui.CounterCorner.SelectedIndex = $(if($c -ge 1 -and $c -le 4){$c-1}else{0})
        $script:Ui.CounterCorner.IsEnabled = ($c -ne 0)
        # A profile from before the speed-up has it off, and one from before its fade fades nothing in.
        $script:Ui.EditCache.IsChecked=[bool]$Profile.nr_cache
        $script:Ui.EditCacheFade.IsChecked=[bool]$Profile.nr_cache_fade
        $script:Ui.Dx12Async.IsChecked=[bool]$Profile.nr_dx12_async
        $lag=$(if($Profile.PSObject.Properties.Name -contains 'nr_dx12_async_lag' -and $null -ne $Profile.nr_dx12_async_lag){[int]$Profile.nr_dx12_async_lag}else{2})
        $script:Ui.Dx12AsyncLag.SelectedItem=$(switch($lag){ 1 {$script:Ui.Dx12AsyncLag1} 3 {$script:Ui.Dx12AsyncLag3} 4 {$script:Ui.Dx12AsyncLag4} 0 {$script:Ui.Dx12AsyncLag0} default {$script:Ui.Dx12AsyncLag2} })
        # One from before the choice runs NR inside the game, as Install NR did then.
        $script:Ui.Dx12Inproc.IsChecked=$(if($Profile.PSObject.Properties.Name -contains 'nr_dx12_inproc'){[bool]$Profile.nr_dx12_inproc}else{$true})
        $every=[int]$Profile.nr_every
        $script:Ui.EveryFrame.SelectedIndex=$(if($every -ge 1 -and $every -le $script:Ui.EveryFrame.Items.Count){$every-1}else{0})
        # A profile from before the presets ran A, the only network there was.
        $script:Ui.PresetChoice.SelectedItem=$(if([string]$Profile.preset -eq 'B'){$script:Ui.PresetB}else{$script:Ui.PresetA})
        Update-PacingState
    } finally { $script:ApplyingProfile=$false }
}
# The networks this release has weights for, from the backend: Install NR takes B out of a 310.9.16
# DLL beside A. One without them is not offered, and a choice of it shows A again, saving nothing.
function Show-Presets($Presets) {
    if($null -eq $Presets) { return }
    $script:Ui.PresetB.IsEnabled=[bool]$Presets.B
    if(-not $Presets.B -and $script:Ui.PresetChoice.SelectedItem -eq $script:Ui.PresetB) {
        $script:ApplyingProfile=$true
        try { $script:Ui.PresetChoice.SelectedItem=$script:Ui.PresetA } finally { $script:ApplyingProfile=$false }
    }
}
# The GPU image path takes every frame, in step with the game, or stands aside (issue #17):
# with it on, asynchronous mode and every Nth frame are greyed and kept for when it is off.
function Update-PacingState([bool]$Busy=[bool]$script:Busy) {
    $free=-not $Busy -and -not [bool]$script:Ui.GpuImagePath.IsChecked
    foreach($name in @('AsyncMode','EveryLabel','EveryFrame')) { $script:Ui[$name].IsEnabled=$free }
    # The speed-up is NR's DirectX 12 DLL's (src/xess/nr_xess.c `cache=`): offered there alone.
    $script:Ui.EditCache.IsEnabled=-not $Busy -and $script:Ui.Api.SelectedIndex -eq 2
    # Its fade (`cache_fade=`) is a choice of its own, and one only with the speed-up on.
    $script:Ui.EditCacheFade.IsEnabled=[bool]$script:Ui.EditCache.IsEnabled -and [bool]$script:Ui.EditCache.IsChecked
    $script:Ui.Dx12Async.IsEnabled=-not $Busy -and $script:Ui.Api.SelectedIndex -eq 2
    $script:Ui.Dx12Inproc.IsEnabled=-not $Busy -and $script:Ui.Api.SelectedIndex -eq 2
    $lagOn=[bool]$script:Ui.Dx12Async.IsEnabled -and [bool]$script:Ui.Dx12Async.IsChecked
    $script:Ui.Dx12AsyncLagLabel.IsEnabled=$lagOn
    $script:Ui.Dx12AsyncLag.IsEnabled=$lagOn
}
function Select-Dx12Mode([string]$Which) {
    if($script:ApplyingProfile) { return }
    $other=$(if($Which -eq 'async'){ 'EditCache' }else{ 'Dx12Async' })
    if([bool]$script:Ui[$other].IsChecked) {
        $prev=$script:ApplyingProfile
        $script:ApplyingProfile=$true
        try { $script:Ui[$other].IsChecked=$false } finally { $script:ApplyingProfile=$prev }
    }
    Update-PacingState
    Request-Pacing
}
# Mutual exclusion: checking DX12 async clears EditCache and vice versa.
# is saved at once, into the installed game's nr-env.txt too, and waits for a running action.
# The network is saved the same way, as 'preset', which words its own progress.
# ---- a pacing field the user did NOT touch takes the file's value ----
#
# `Profile-FromWindow` reads this window's controls, and those hold the values the profile had
# when they were filled: `Apply-Profile` runs after discover, dependencies, install and a saved
# pacing, and never on the `status` poll. The in-game panel writes both `nr-env.txt` and `windows-profile.json` while
# the window sits open. So sending every control's current value would write a stale pacing over
# the panel's - the exact regression that made this file stop writing `nr-env.txt` in the first
# place.
#
# The distinction that matters is "did the user move this control", and `$script:LastProfile`
# answers it: it is the profile the controls were last filled from, so a control still showing
# that value was not touched. Only those fields take the file's value. A field the user DID change
# keeps the user's choice, which is what the controls are for.
#
# Its own function so the self-test can call it: this decision is the thing that has to be right,
# and a check that reproduces the logic instead of calling it would pass with the logic deleted.
#
# **`$RequestValues` is the ordered dictionary `Profile-FromWindow` builds**, and the assignment
# below relies on that - `[ordered]@{}` takes `$dict[$key]=`, a `[pscustomobject]` does not and
# throws "Unable to index into an object of type PSObject". The first version of the self-test
# passed a PSObject and the function silently threw, which is why the check proved nothing: it
# caught the exception only when the test itself was hardened.
function Merge-PacingFromProfile($RequestValues, $LastProfile, $Fresh) {
    if(-not $Fresh) { return $RequestValues }
    # The upscaler NR stands in front of in a DirectX 12 game has no control here either.
    foreach($key in @('nr_async','nr_every','gpu_image_path','preset','upscaler','change_metric','compute_backend','menu_graphs','menu_counter','nr_cache','nr_cache_fade','nr_dx12_async','nr_dx12_async_lag','nr_dx12_inproc')) {
        if(-not ($Fresh.PSObject.Properties.Name -contains $key)) { continue }
        $was=$null
        if($LastProfile -and ($LastProfile.PSObject.Properties.Name -contains $key)) {
            $was=$LastProfile.$key
        }
        $now=$RequestValues[$key]
        # A field the window does not carry at all (the network, which is the panel's) is taken
        # from the file unconditionally: there is no control here that could have been moved.
        # `Contains` belongs to the OrderedDictionary; a PSObject has properties instead. Both are
        # handled because the first version of this reached for `Contains` on everything and threw
        # on a PSObject - and a throw inside the `if` condition is a silently skipped check.
        $carried = $true
        if($RequestValues -is [System.Collections.IDictionary]) {
            $carried = $RequestValues.Contains($key)
        } elseif($RequestValues.PSObject.Properties.Name -notcontains $key) {
            $carried = $false
        }
        if(-not $carried -or "$was" -eq "$now") { $RequestValues[$key]=$Fresh.$key }
    }
    return $RequestValues
}

function Request-Pacing([string]$Action='pacing') {
    if($script:ApplyingProfile) { return }
    if($script:Busy) { $script:PacingDue=$Action } else { $script:PacingDue=$null; Start-Bridge $Action }
}
function Set-Busy([bool]$Busy) {
    foreach($name in @('GameList','LibraryMode','ManualMode','DllPath','GamePath','PythonPath','Api','GameArgs','Fossilize','BrowseDll','BrowseGame','BrowsePython','FindPython','Check','Dependencies','Install','Uninstall','Launch','Toggle','SpeedTest','Report','ControlsToggle','ControlsLaunch','ResetSettings','GpuImagePath','ChangeMetric','BackendChoice','PresetChoice','GraphsCheck','CounterCheck','CounterCorner')) { $script:Ui[$name].IsEnabled=-not $Busy }
    $script:Ui.RefreshGames.IsEnabled=-not $Busy -and -not $script:GamesJob
    # A panel edit made while an action ran waited in PendingPanel; this is where it goes out.
    if(-not $Busy) { Flush-PendingPanel }
    Update-PacingState $Busy
    if(-not $Busy) { $script:Ui.CounterCorner.IsEnabled = [bool]$script:Ui.CounterCheck.IsChecked }
    $script:Ui.KnobRows.IsEnabled=(-not $Busy -or ($script:Busy -and $script:Busy.Action -eq 'settings-save'))
    # An indeterminate ProgressBar animates while collapsed too: 6 % of a core, the window idle.
    $script:Ui.Spinner.IsIndeterminate=$Busy
    $script:Ui.Spinner.Visibility=$(if($Busy){'Visible'}else{'Collapsed'})
}
function Start-Bridge([string]$Action,[string]$Destination='', [bool]$Quiet=$false, $Extra=$null) {
    $python=$script:Ui.PythonPath.Text.Trim()
    if($Action -eq 'discover') { $python=$script:BootPython }
    if(-not $python -or -not (Test-Path -LiteralPath $python -PathType Leaf)) {
        if(-not $Quiet) { Set-Progress 'PythonMissing' }
        return
    }
    try {
        [IO.Directory]::CreateDirectory($script:Work) | Out-Null
        $id=[Guid]::NewGuid().ToString('N')
        $output=Join-Path $script:Work ('result-'+$id+'.json')
        $request=Join-Path $script:Work ('request-'+$id+'.json')
        $stdout=Join-Path $script:Work ('action-'+$id+'.stdout.log')
        $stderr=Join-Path $script:Work ('action-'+$id+'.stderr.log')
        $args=@($script:Bridge,$Action,'--root',$script:Root,'--output',$output)
        if($Action -ne 'discover') {
            $requestValues=Profile-FromWindow
            if($Extra) { foreach($key in $Extra.Keys) { $requestValues[$key]=$Extra[$key] } }
            if($Action -in @('pacing','preset')) {
                $fresh=$null
                try { $fresh=Read-Json (Join-Path $script:Work 'windows-profile.json') } catch { $fresh=$null }
                $requestValues=Merge-PacingFromProfile $requestValues $script:LastProfile $fresh
            }
            Write-Json $request $requestValues; $args+=@('--input',$request)
        }
        if($Destination) { $args+=@('--destination',$Destination) }
        $proc=Start-Process -FilePath $python -ArgumentList (($args | ForEach-Object { Quote-Argument $_ }) -join ' ') -WorkingDirectory $script:Root -WindowStyle Hidden -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
        # Windows PS 5 needs the native handle retained before the first HasExited poll.
        $null=$proc.Handle
        $job=[pscustomobject]@{Process=$proc;Action=$Action;Output=$output;Request=$request;Stdout=$stdout;Stderr=$stderr;Started=[DateTime]::UtcNow}
        if($Quiet) { $script:StatusJob=$job } else {
            $script:Busy=$job; Set-Busy $true
            Set-Progress ('Loading.'+$Action)
        }
    } catch { if(-not $Quiet) { Set-Progress 'ActionFailed'; $script:Ui.Details.Text=$_.Exception.Message; Set-Busy $false } }
}
function Set-EffectColour([bool]$Enabled) {
    $key=$(if($Enabled){'Good'}else{'Muted'})
    foreach($name in 'EffectState','ControlsEffectState') { $script:Ui[$name].SetResourceReference([Windows.Controls.TextBlock]::ForegroundProperty,$key) }
}
function Format-Warnings($Value) {
    # Each in this language when it has a sentence here, else as the backend words it.
    foreach($item in @($Value.warnings)) {
        if(-not $item) { continue }
        $key='Warn.'+[string]$item.name
        if($script:Strings[$script:Language].ContainsKey($key)) { [string]::Format((T $key),[object[]]@($item.values)) }
        else { [string]$item.detail }
    }
}
function Show-Speed($Value) {
    # The last speed test, for each network it measured: the network's own time for a frame at each
    # size and render scale, the frame rate that time allows, and why a game's stays below it.
    $script:LastSpeed=$Value
    $cases=@($Value.cases | Where-Object { $_ -and ($_.network_ms -or $_.round_trip_ms) })
    if(-not $cases.Count) { $script:Ui.SpeedState.Text=''; return }
    # Each case names its network, as both are measured; a result from before names one for all.
    foreach($case in $cases) { if(-not $case.preset) { $case | Add-Member -Force NoteProperty preset ([string]$Value.preset) } }
    $lines=@()
    foreach($network in @($cases | ForEach-Object { [string]$_.preset } | Select-Object -Unique)) {
        $mine=@($cases | Where-Object { [string]$_.preset -eq $network })
        $device=$(if($network){[string]::Format((T 'SpeedPreset'),[string]$Value.device,$network)}else{[string]$Value.device})
        $backend=$null
        if($Value.PSObject.Properties['networks'] -and $Value.networks) {
            $netInfo=@($Value.networks | Where-Object { $_ -and [string]$_.preset -eq $network } | Select-Object -First 1)
            if($netInfo.Count -and $netInfo[0].PSObject.Properties['backend'] -and $netInfo[0].backend) { $backend=[string]$netInfo[0].backend }
        }
        if(-not $backend -and $Value.PSObject.Properties['backend'] -and $Value.backend) { $backend=[string]$Value.backend }
        if($backend) {
            $bkey='SpeedBackend.'+$backend
            $bname=$(if($script:Strings[$script:Language].ContainsKey($bkey)){T $bkey}else{$backend})
            $device="$device, $bname"
        }
        $lines+=[string]::Format((T 'SpeedHead'),$device)
        foreach($scale in @($mine | ForEach-Object { [double]$_.render_scale } | Select-Object -Unique)) {
            $items=@($mine | Where-Object { [double]$_.render_scale -eq $scale } | ForEach-Object {
                $ms=$(if($_.network_ms){[double]$_.network_ms}else{[double]$_.round_trip_ms})
                [string]::Format((T 'SpeedCase'),$_.width,$_.height,[Math]::Round($ms),[Math]::Floor(1000/$ms)) })
            $lines+=[string]::Format((T 'SpeedScale'),$scale.ToString('0.0#',[Globalization.CultureInfo]::InvariantCulture),($items -join '; '))
        }
    }
    $lines+=(T 'SpeedNote')
    $script:Ui.SpeedState.Text=($lines -join "`n")
}
function Show-Status($Value) {
    $enabled=[bool]$Value.trigger_exists
    if($null -ne $Value.effect_on) { $enabled=[bool]$Value.effect_on }
    $script:LastStatus=$Value
    $script:Ui.EffectState.Text=$(if($enabled){T 'EffectOn'}else{T 'EffectOff'})
    $script:Ui.Toggle.Content=$(if($enabled){T 'Disable'}else{T 'Enable'})
    $script:Ui.ControlsToggle.Content=$script:Ui.Toggle.Content
    $script:Ui.ControlsEffectState.Text=$script:Ui.EffectState.Text
    Set-EffectColour $enabled
    $count=$Value.processed
    if($null -eq $count -and $Value.counts) { $count=$Value.counts.processed }
    $refused=$Value.rejected
    if($null -eq $refused -and $Value.counts) { $refused=$Value.counts.rejected }
    if($null -eq $count) { $count=0 }
    if($null -eq $refused) { $refused=0 }
    $shape=''
    if($Value.network_shape -and $Value.network_shape.Count -eq 2) { $shape=[string]::Format((T 'Network'),$Value.network_shape[0],$Value.network_shape[1]) }
    $kind=$(if($Value.counts_complete -eq $false){T 'TailFrames'}else{T 'Frames'})
    if($Value.game_elevated -and -not $Value.fresh_frames) {
        # From the proxy's record: as administrator the game never loads NR's layer.
        Set-RuntimeText $(if($Value.uac_enabled -eq $false){'GameElevatedUacOff'}else{'GameElevated'})
    } elseif($Value.fresh_frames -or $Value.game_connected) {
        Set-RuntimeText 'Processing' @($kind,$count,$refused,$shape)
    } elseif([int]$count -gt 0) {
        Set-RuntimeText 'Historical' @($count,$refused)
    } else { Set-RuntimeText 'WaitingFrames' }
    if($Value.PSObject.Properties['speed_test']) { Show-Speed $Value.speed_test }
    if($Value.PSObject.Properties['presets']) { Show-Presets $Value.presets }
    $script:Ui.FrameReadout.Text=''
    if($Value.last_frame -and $Value.network_shape -and $Value.network_shape.Count -eq 2) {
        $frame=$Value.last_frame
        if($null -ne $frame.ready_wait_ms -and $null -ne $frame.work_ms) {
            $script:Ui.FrameReadout.Text=[string]::Format((T 'FrameReadoutDX12'),$frame.width,$frame.height,
                $Value.network_shape[0],$Value.network_shape[1],[Math]::Round([double]$frame.ready_wait_ms,1),[Math]::Round([double]$frame.work_ms,1))
        } else {
            $script:Ui.FrameReadout.Text=[string]::Format((T 'FrameReadout'),$frame.width,$frame.height,[Math]::Round([double]$frame.seconds*1000),$Value.network_shape[0],$Value.network_shape[1])
        }
    }
}
function Finish-Bridge($Job,[bool]$Quiet) {
    $Job.Process.WaitForExit()
    if(-not $Quiet) {
        $exitCode=$Job.Process.ExitCode
        $measuredCode=$(if($null -eq $exitCode){'unavailable'}else{[string]$exitCode})
        [IO.File]::WriteAllText(($Job.Output+'.exit.txt'),$measuredCode,[Text.UTF8Encoding]::new($false))
    }
    $value=Read-Json $Job.Output
    if($Quiet) {
        if($value -and $value.ok) { Show-Status $value }
        elseif($value) { Set-RuntimeText 'StatusUnavailable' }
        foreach($path in @($Job.Output,$Job.Request,$Job.Stdout,$Job.Stderr)) {
            if($path -and (Test-Path -LiteralPath $path)) { Remove-Item -LiteralPath $path -ErrorAction SilentlyContinue }
        }
        $script:StatusJob=$null; return
    }
    if(-not $value) {
        Restore-SettingsFailure $Job
        Set-Progress 'NoResult'
        $script:Ui.Details.Text=$(if(Test-Path -LiteralPath $Job.Stderr){[IO.File]::ReadAllText($Job.Stderr)}else{T 'ResultMissing'})
    } else {
        $script:Ui.Details.Text=($value | ConvertTo-Json -Depth 10)
        if($value.PSObject.Properties['presets']) { Show-Presets $value.presets }
        if($value.ok) {
            Set-Progress ('Done.'+$Job.Action)
            if($Job.Action -in @('install','uninstall') -and $value.steam_restored) { Set-Progress ('Done.'+$Job.Action+'-steam') }
            if($Job.Action -eq 'on' -and $value.warning -eq 'game_without_nr') { Set-Progress 'GameWithoutNr' }
            if($Job.Action -eq 'on' -and $value.warning -eq 'game_elevated') { Set-Progress $(if($value.uac_enabled -eq $false){'GameElevatedUacOff'}else{'GameElevated'}) }
            if($Job.Action -in @('pacing','preset') -and -not $value.applied) { Set-Progress ('Done.'+$Job.Action+'-later') }
            if($Job.Action -eq 'speedtest') {
                Show-Speed $value.speed_test
                $script:Ui.Progress.Text=(T 'Done.speedtest')+"`n"+$script:Ui.SpeedState.Text
            }
            if($Job.Action -in @('check','install')) {
                # What would keep NR from the game without stopping the install, said here rather
                # than left in the details.
                $notes=@(Format-Warnings $value)
                if($notes.Count) { $script:Ui.Progress.Text=$script:Ui.Progress.Text+' '+($notes -join ' ') }
            }
            if($value.profile -and $Job.Action -in @('discover','dependencies','install')) { Apply-Profile $value.profile }
            # What was saved is what the next change is measured against, and what the controls show:
            # against the profile the window opened with, a control moved back (OpenCL, then Vulkan
            # again) looked untouched and took the file's value, and the change back was lost. A
            # change made while this one was saved is newer, and goes out next.
            if($value.profile -and $Job.Action -in @('pacing','preset') -and -not $script:PacingDue) { Apply-Profile $value.profile }
            if($Job.Action -eq 'discover' -and -not $value.profile -and $value.candidates.Count) { $script:Ui.PythonPath.Text=[string]$value.candidates[0] }
            if($Job.Action -eq 'discover' -and $script:GameMode -eq 'library' -and -not $script:GameResult) { Start-Games $false }
            if($Job.Action -eq 'install') { $script:Installed=$true }
            if($Job.Action -eq 'uninstall') { $script:Installed=$false }
            # The list's labels follow: NR installed, updated or taken out.
            if($Job.Action -in @('install','uninstall') -and $script:GameResult) { $script:GamesDue=$true }
            if($Job.Action -in @('discover','install')) {
                $script:SettingsReload=$true
                if($Job.Action -eq 'install' -or $value.profile) { $script:Ui.Pages.SelectedItem=$script:Ui.ControlsTab }
            }
            if($Job.Action -in @('settings','settings-save','settings-reset')) {
                Apply-NrSettings $value
                if($Job.Action -ne 'settings' -and -not $script:PendingSettings.Count) { Set-SettingsState 'SettingsSaved' }
            }
            if($Job.Action -in @('on','off','status')) { Show-Status $value }
        } else {
            $failed=@($value.checks | Where-Object { -not $_.ok } | ForEach-Object { [string]$_.name })
            if($Job.Action -eq 'check' -and $failed.Count -eq 1 -and $failed[0] -eq 'python_packages') {
                # Install prepares a Python of its own when only the packages are missing.
                Set-Progress 'PackagesLater'
            } elseif($failed.Count -or -not $value.error) {
                Set-Progress 'FixChecks'
                # The items themselves after ours, as the backend words them: a user who saw
                # only "fix the reported items" had a JSON to read to learn which (issue #12).
                $items=@($value.checks | Where-Object { -not $_.ok } | ForEach-Object { [string]$_.name+': '+[string]$_.detail })
                if($items.Count) { $script:Ui.Progress.Text=(T 'FixChecks')+' '+($items -join ' | ') }
                $script:Ui.CheckDetails.IsExpanded=$true
            } else {
                # The backend's own sentence after ours: it names the game, Steam or file at fault.
                Set-Progress 'ActionFailed'
                $script:Ui.Progress.Text=(T 'ActionFailed')+' '+[string]$value.error
            }
            Restore-SettingsFailure $Job
        }
    }
    if($Job.Action -eq 'check' -and $script:InstallAfterCheck) {
        # Install NR asked for this check. A Python without its packages is Install NR's to prepare.
        $script:InstallAfterCheck=$false
        $failed=@($(if($value){$value.checks}) | Where-Object { $_ -and -not $_.ok } | ForEach-Object { [string]$_.name })
        if($value -and ($value.ok -or ($failed.Count -eq 1 -and $failed[0] -eq 'python_packages'))) {
            if(Confirm-Install $value) { $script:InstallDue=$true } else { Set-Progress 'InstallCancelled' }
        }
    }
    $script:Busy=$null; Set-Busy $false
    if($Job.Action -eq 'discover') { $script:Ui.MainScroll.ScrollToTop() }
    # A first installation is followed by the speed test, once: what NR does here at its best. The
    # timer starts it after the settings the installation reloads, so its words are the last.
    if($Job.Action -eq 'install' -and $value -and $value.ok -and $value.speed_test_due) { $script:SpeedTestDue=$true }
}
# The games on this PC (`windows_wizard.py games`, game_library.py): a job of its own beside the
# window's actions, so the window stays usable while it looks; read from a cache after the first time.
$script:GamesJob=$null
$script:InstallAfterCheck=$false
$script:InstallDue=$false
$script:GamesDue=$false
$script:GameResult=$null
$script:GameItems=@()
$script:SelectedGame=$null
$script:LoadingGames=$false
$script:FillingGame=$false
$script:GameMode='library'
$script:LibraryKey='Library.loading'
$script:LibraryValues=@()
$script:IconCache=@{}
$script:ApiChips=@{vk='Vulkan';dx12='DX12';dx11='DX11';dx10='DX10';dx9='DX9';dx8='DX8';gl='OpenGL';cl='OpenCL'}
$script:ApiNames=@{vk='Vulkan';dx12='DirectX 12';dx11='DirectX 11';dx10='DirectX 10';dx9='DirectX 9';dx8='DirectX 8';gl='OpenGL';cl='OpenCL'}
$script:UpscalerChips=@{xess='XeSS';fsr31='FSR 3.1';fsr2='FSR 2';dlss='DLSS'}
$script:SourceNames=[ordered]@{steam='Steam';epic='Epic';gog='GOG';xbox='Xbox';ubisoft='Ubisoft';ea='EA';battlenet='Battle.net'}
function Set-LibraryNote([string]$Key,[object[]]$Values=@()) {
    $script:LibraryKey=$Key; $script:LibraryValues=$Values
    $script:Ui.LibraryNote.Text=[string]::Format((T $Key),$Values)
}
function Start-Games([bool]$Refresh=$false) {
    if($script:GamesJob) { return }
    $python=$script:Ui.PythonPath.Text.Trim()
    if(-not $python) { $python=$script:BootPython }
    if(-not $python -or -not (Test-Path -LiteralPath $python -PathType Leaf)) { Set-LibraryNote 'Library.python'; return }
    try {
        [IO.Directory]::CreateDirectory($script:Work) | Out-Null
        $id=[Guid]::NewGuid().ToString('N')
        $job=[pscustomobject]@{Output=(Join-Path $script:Work ('games-'+$id+'.json')); Request=(Join-Path $script:Work ('games-request-'+$id+'.json'))
            Stdout=(Join-Path $script:Work ('games-'+$id+'.stdout.log')); Stderr=(Join-Path $script:Work ('games-'+$id+'.stderr.log')); Process=$null}
        Write-Json $job.Request @{refresh=$Refresh}
        $arguments=@($script:Bridge,'games','--root',$script:Root,'--output',$job.Output,'--input',$job.Request)
        $job.Process=Start-Process -FilePath $python -ArgumentList (($arguments | ForEach-Object { Quote-Argument $_ }) -join ' ') -WorkingDirectory $script:Root -WindowStyle Hidden -RedirectStandardOutput $job.Stdout -RedirectStandardError $job.Stderr -PassThru
        $null=$job.Process.Handle
        $script:GamesJob=$job
        $script:Ui.RefreshGames.IsEnabled=$false
        Set-LibraryNote 'Library.loading'
    } catch { Set-LibraryNote 'Library.failed' @($_.Exception.Message) }
}
function Finish-Games($Job) {
    $Job.Process.WaitForExit()
    $value=$null
    try { $value=Read-Json $Job.Output } catch { $value=$null }
    $failure=$(if($value -and $value.error){[string]$value.error}elseif(Test-Path -LiteralPath $Job.Stderr){([IO.File]::ReadAllText($Job.Stderr).Trim() -split "`n")[-1]}else{''})
    foreach($path in @($Job.Output,$Job.Request,$Job.Stdout,$Job.Stderr)) { if(Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -ErrorAction SilentlyContinue } }
    $script:GamesJob=$null
    $script:Ui.RefreshGames.IsEnabled=-not $script:Busy
    if($value -and $value.ok) { $script:GameResult=$value; Show-Games }
    else { Set-LibraryNote 'Library.failed' @($(if($failure){$failure}else{T 'ResultMissing'})) }
}
function New-Chip([string]$Text,[string]$Kind,$Tip=$null) { [pscustomobject]@{Text=$Text; Kind=$Kind; Tip=$Tip} }
function Get-ApiIndex([string]$Api) { switch($Api) { 'dxvk' {1} 'd3d12' {2} default {0} } }
function Get-ApiChoice { switch($script:Ui.Api.SelectedIndex) { 1 {'dxvk'} 2 {'d3d12'} default {'vulkan'} } }
# The API label a way of NR's goes through: DirectX 12's, the older Direct3D DXVK takes, Vulkan's.
function Get-WayApi($Way) { switch([string]$Way.api) { 'd3d12' {'dx12'} 'vulkan' {'vk'} default {[string]$Way.via} } }
function Format-Way($Game,$Way) {
    $text=switch([string]$Way.api) {
        'd3d12' { T ('Way.d3d12.'+$(if([string]$Way.via -in @('xess','fsr31','optiscaler','optiscaler_plugin')){[string]$Way.via}else{'xess'})) }
        'dxvk' { [string]::Format((T 'Way.dxvk'),$script:ApiNames[[string]$Way.via]) }
        default { T 'Way.vulkan' }
    }
    # Another build of the game than the one its launcher starts: DOOMx64vk.exe, MK11_DX12.exe.
    if([string]$Way.exe -and [string]$Game.exe -and [string]$Way.exe -ne [string]$Game.exe) { $text+=' · '+[IO.Path]::GetFileName([string]$Way.exe) }
    return $text
}
function Get-GameIcon($Game) {
    $key=[string]$Game.icon+'|'+[string]$Game.exe
    if($script:IconCache.ContainsKey($key)) { return $script:IconCache[$key] }
    $image=$null
    try {
        if([string]$Game.icon -and (Test-Path -LiteralPath ([string]$Game.icon) -PathType Leaf)) {
            # Steam's and the Xbox app's own pictures, read once and let go of.
            $bitmap=[Windows.Media.Imaging.BitmapImage]::new()
            $bitmap.BeginInit(); $bitmap.CacheOption=[Windows.Media.Imaging.BitmapCacheOption]::OnLoad; $bitmap.DecodePixelWidth=64
            $bitmap.UriSource=[Uri]::new([string]$Game.icon); $bitmap.EndInit(); $bitmap.Freeze(); $image=$bitmap
        } elseif([string]$Game.exe -and -not $Game.protected -and (Test-Path -LiteralPath ([string]$Game.exe) -PathType Leaf)) {
            # The icon in the game's executable, as Explorer shows it.
            $icon=[Drawing.Icon]::ExtractAssociatedIcon([string]$Game.exe)
            if($icon) {
                try { $image=[Windows.Interop.Imaging]::CreateBitmapSourceFromHIcon($icon.Handle,[Windows.Int32Rect]::Empty,[Windows.Media.Imaging.BitmapSizeOptions]::FromEmptyOptions()); $image.Freeze() }
                finally { $icon.Dispose() }
            }
        }
    } catch { $image=$null }
    $script:IconCache[$key]=$image
    return $image
}
# The release NR in a game came from, as the label and the notes name it.
function Get-NrVersion($Game) { $(if([string]$Game.nr_version){[string]$Game.nr_version}else{T 'Old.unknown'}) }
# Install NR is Update NR for a game whose NR came from another release.
function Update-InstallButton {
    $script:Ui.Install.Content=T $(if($script:SelectedGame -and $script:SelectedGame.nr_update){'UpdateNr'}else{'Install'})
}
function New-GameItem($Game) {
    $ways=@($Game.ways | Where-Object { $_ })
    $first=$(if($ways.Count){$ways[0]}else{$null})
    $wayApi=$(if($first){Get-WayApi $first}else{''})
    $chips=[Collections.Generic.List[object]]::new()
    foreach($api in @($Game.apis | Where-Object { $_ })) {
        if($script:ApiChips.ContainsKey([string]$api)) { $chips.Add((New-Chip $script:ApiChips[[string]$api] $(if([string]$api -eq $wayApi){'way'}else{'api'}))) }
    }
    foreach($name in @($Game.upscalers | Where-Object { $_ })) {
        if($script:UpscalerChips.ContainsKey([string]$name)) { $chips.Add((New-Chip $script:UpscalerChips[[string]$name] 'upscaler')) }
    }
    if($Game.optiscaler) { $chips.Add((New-Chip 'OptiScaler' 'upscaler')) }
    if($Game.nr_update) { $chips.Add((New-Chip (T 'Badge.update') 'warn' ([string]::Format((T 'Tip.update'),(Get-NrVersion $Game))))) }
    elseif($Game.installed) { $chips.Add((New-Chip (T 'Badge.installed') 'good')) }
    if(@($Game.anticheat | Where-Object { $_ }).Count) { $chips.Add((New-Chip (T 'Badge.anticheat') 'warn' (T 'AnticheatTip'))) }
    $reason='Reason.'+[string]$Game.reason
    if(-not $script:Strings[$script:Language].ContainsKey($reason)) { $reason='Reason.unknown' }
    $name=[string]$Game.name
    return [pscustomobject]@{Name=$name; Initial=$(if($name){$name.Substring(0,1).ToUpperInvariant()}else{'?'}); Icon=(Get-GameIcon $Game)
        Badges=$chips.ToArray(); Note=$(if($first){Format-Way $Game $first}else{T $reason}); NoteKind=$(if($first){'way'}else{'bad'})
        SourceText=$(if($script:SourceNames.Contains([string]$Game.source)){$script:SourceNames[[string]$Game.source]}else{T 'Source.other'})
        Source=[string]$Game.source; Ready=[bool]$first; Game=$Game; Tip=$(if([string]$Game.exe){[string]$Game.exe}else{[string]$Game.folder})}
}
# Whether `Path` is one of the executables a game's entry names.
function Test-GameExe($Game,[string]$Path) {
    if(-not $Path -or -not $Game) { return $false }
    foreach($exe in @([string]$Game.exe) + @($Game.ways | Where-Object { $_ } | ForEach-Object { [string]$_.exe })) {
        if($exe -and [string]::Equals($exe,$Path,[StringComparison]::OrdinalIgnoreCase)) { return $true }
    }
    return $false
}
function Test-GameVisible($Item) {
    $text=$script:Ui.GameSearch.Text.Trim()
    if($text -and $Item.Name.IndexOf($text,[StringComparison]::OrdinalIgnoreCase) -lt 0) { return $false }
    $source=$(if($script:Ui.GameSource.SelectedItem){[string]$script:Ui.GameSource.SelectedItem.Tag}else{''})
    if($source -and $Item.Source -ne $source) { return $false }
    if($script:Ui.OnlyNr.IsChecked -and -not $Item.Ready) { return $false }
    return $true
}
function Update-GameView {
    if($script:Ui.GameList.ItemsSource) { [Windows.Data.CollectionViewSource]::GetDefaultView($script:Ui.GameList.ItemsSource).Refresh() }
}
function Update-SourceChoices {
    $wanted=$(if($script:Ui.GameSource.SelectedItem){[string]$script:Ui.GameSource.SelectedItem.Tag}else{''})
    $games=@($script:GameItems)
    $script:LoadingGames=$true
    try {
        $script:Ui.GameSource.Items.Clear()
        $all=[Windows.Controls.ComboBoxItem]::new(); $all.Content=(T 'SourceAll')+' ('+$games.Count+')'; $all.Tag=''
        $null=$script:Ui.GameSource.Items.Add($all)
        $chosen=$all
        foreach($source in @($script:SourceNames.Keys) + @('other')) {
            $count=@($games | Where-Object { $_.Source -eq $source }).Count
            if(-not $count) { continue }
            $item=[Windows.Controls.ComboBoxItem]::new(); $item.Tag=$source
            $item.Content=$(if($source -eq 'other'){T 'Source.other'}else{$script:SourceNames[$source]})+' ('+$count+')'
            $null=$script:Ui.GameSource.Items.Add($item)
            if($source -eq $wanted) { $chosen=$item }
        }
        $script:Ui.GameSource.SelectedItem=$chosen
    } finally { $script:LoadingGames=$false }
}
function Show-Games {
    if(-not $script:GameResult) { return }
    $script:GameItems=@(@($script:GameResult.games | Where-Object { $_ }) | ForEach-Object { New-GameItem $_ })
    $script:LoadingGames=$true
    try {
        $script:Ui.GameList.ItemsSource=$script:GameItems
        [Windows.Data.CollectionViewSource]::GetDefaultView($script:Ui.GameList.ItemsSource).Filter=[Predicate[object]]{ param($item) Test-GameVisible $item }
    } finally { $script:LoadingGames=$false }
    Update-SourceChoices
    Update-GameView
    # The game the window already names, as the profile or a choice left it.
    $match=$null
    $path=$script:Ui.GamePath.Text.Trim()
    foreach($item in $script:GameItems) { if(Test-GameExe $item.Game $path) { $match=$item; break } }
    $script:LoadingGames=$true
    try { $script:Ui.GameList.SelectedItem=$match } finally { $script:LoadingGames=$false }
    $script:SelectedGame=$(if($match){$match.Game}else{$null})
    if($match) { $script:Ui.GameList.ScrollIntoView($match) }
    Update-ApiNote
    Update-InstallButton
    $ready=@($script:GameItems | Where-Object { $_.Ready }).Count
    if($script:GameItems.Count) { Set-LibraryNote 'Library.found' @($script:GameItems.Count,$ready) } else { Set-LibraryNote 'Library.none' }
}
# A game chosen in the list names its executable and its API, the first of NR's ways into it.
function Select-LibraryGame($Item) {
    $game=$Item.Game
    $script:SelectedGame=$game
    $ways=@($game.ways | Where-Object { $_ })
    # A game with NR in it keeps the executable and the API NR was installed for: another would be
    # refused until Remove NR.
    $way=$null
    if($game.installed -and [string]$game.nr_api) { $way=@($ways | Where-Object { [string]$_.api -eq [string]$game.nr_api }) | Select-Object -First 1 }
    if(-not $way -and $ways.Count) { $way=$ways[0] }
    $exe=$(if($game.installed -and [string]$game.nr_exe -and (Test-GameExe $game ([string]$game.nr_exe))){[string]$game.nr_exe}elseif($way){[string]$way.exe}else{[string]$game.exe})
    $script:FillingGame=$true
    try {
        if($exe) { $script:Ui.GamePath.Text=$exe }
        if($way) { $script:Ui.Api.SelectedIndex=Get-ApiIndex ([string]$way.api) }
        elseif($game.installed -and [string]$game.nr_api) { $script:Ui.Api.SelectedIndex=Get-ApiIndex ([string]$game.nr_api) }
    } finally { $script:FillingGame=$false }
    Update-ApiNote
    Update-InstallButton
}
# Another API chosen for the game in the list: that way's executable (DOOM's Vulkan one, say).
function Follow-ApiChoice {
    $game=$script:SelectedGame
    if(-not $game) { return }
    $way=@($game.ways | Where-Object { $_ -and [string]$_.api -eq (Get-ApiChoice) }) | Select-Object -First 1
    if($way) {
        $script:FillingGame=$true
        try { $script:Ui.GamePath.Text=[string]$way.exe } finally { $script:FillingGame=$false }
    }
    Update-ApiNote
}
# What the game must do for the API chosen: turn its upscaler on, or run on that API.
function Update-ApiNote {
    $note=''
    $game=$script:SelectedGame
    if($game) {
        $api=Get-ApiChoice
        $way=@($game.ways | Where-Object { $_ -and [string]$_.api -eq $api }) | Select-Object -First 1
        $several=@($game.apis | Where-Object { $_ -and [string]$_ -ne 'cl' }).Count -gt 1
        if(-not $way) { $note=T 'ApiNote.none' }
        elseif($api -eq 'd3d12') { $note=T ('ApiNote.d3d12.'+$(if([string]$way.via -in @('xess','fsr31','optiscaler','optiscaler_plugin')){[string]$way.via}else{'xess'})) }
        elseif($several -and $api -eq 'dxvk') { $note=[string]::Format((T 'ApiNote.dxvk'),$script:ApiNames[[string]$way.via]) }
        elseif($several) { $note=T 'ApiNote.vulkan' }
        if($game.protected) { $note=($note+' '+(T 'ApiNote.protected')).Trim() }
        if($game.nr_update) { $note=($note+' '+[string]::Format((T 'ApiNote.update'),(Get-NrVersion $game))).Trim() }
        if(@($game.anticheat | Where-Object { $_ }).Count) { $note=($note+' '+(T 'AnticheatTip')).Trim() }
    }
    $script:Ui.ApiNote.Text=$note
    $script:Ui.ApiNote.Visibility=$(if($note){'Visible'}else{'Collapsed'})
}
function Set-GameMode([string]$Mode) {
    $script:GameMode=$Mode
    $script:Ui.LibraryPanel.Visibility=$(if($Mode -eq 'library'){'Visible'}else{'Collapsed'})
    if($Mode -eq 'library' -and $script:Ready -and -not $script:GameResult -and -not $script:GamesJob) { Start-Games $false }
}
# The texts of the list in the window's language.
function Update-GameLanguage {
    $script:Ui.SearchHint.Visibility=$(if($script:Ui.GameSearch.Text){'Collapsed'}else{'Visible'})
    if($script:GameResult) { Show-Games } else { Set-LibraryNote $script:LibraryKey $script:LibraryValues }
    Update-ApiNote
    Update-InstallButton
}
# What Install NR is about to do, from the check run before it: the game, NR's way in, where its
# files go, which of the game's it sets aside, and every warning.
function Format-InstallConfirmation($Value) {
    $plan=$Value.plan
    $game=$script:SelectedGame
    $name=$(if($game){[string]$game.name}else{[IO.Path]::GetFileName($script:Ui.GamePath.Text.Trim())})
    $lines=[Collections.Generic.List[string]]::new()
    $lines.Add([string]::Format((T $(if($plan -and $plan.update){'Confirm.update'}else{'Confirm.install'})),$name))
    $lines.Add('')
    $way=$null
    if($game) { $way=@($game.ways | Where-Object { $_ -and [string]$_.api -eq (Get-ApiChoice) }) | Select-Object -First 1 }
    $lines.Add([string]::Format((T 'Confirm.way'),$(if($way){(Format-Way $game $way) -replace '^NR\s*[:：]\s*',''}else{[string]$script:Ui.Api.SelectedItem.Content})))
    if($plan -and [string]$plan.destination) { $lines.Add([string]::Format((T 'Confirm.folder'),[string]$plan.destination)) }
    $aside=@($(if($plan){$plan.aside}) | Where-Object { $_ })
    $lines.Add($(if($aside.Count){[string]::Format((T 'Confirm.aside'),($aside -join ', '))}else{T 'Confirm.nothing'}))
    foreach($note in @(Format-Warnings $Value)) { if($note) { $lines.Add('• '+$note) } }
    return ($lines -join "`n")
}
function Confirm-Install($Value) {
    $title=T $(if($Value.plan -and $Value.plan.update){'UpdateNr'}else{'Install'})
    return [Windows.MessageBox]::Show($script:Window,(Format-InstallConfirmation $Value),$title,'OKCancel','Question') -eq 'OK'
}
function Pick-File([string]$Title,[string]$Filter,$Control) {
    $dialog=[Microsoft.Win32.OpenFileDialog]::new(); $dialog.Title=$Title; $dialog.Filter=$Filter
    if($dialog.ShowDialog($script:Window)) { $Control.Text=$dialog.FileName }
}
# A registered Python (PEP 514): its ExecutablePath, else python.exe in the key's default value,
# the install folder. A key left with neither names none: 0.0.7 passed that null to Join-Path, and
# the window closed as it opened (#55). Only text here, no drive looked up: Find-BootPython tests it.
function Get-RegistryPython($Key) {
    $path=[string]$Key.GetValue('ExecutablePath')
    if($path) { return $path }
    $folder=[string]$Key.GetValue('')
    if($folder) { return [IO.Path]::Combine($folder,'python.exe') }
    return ''
}
function Find-BootPython {
    $candidates=[Collections.Generic.List[string]]::new()
    if($env:NR_PYTHON) { $candidates.Add($env:NR_PYTHON) }
    # The release's own Python, with numpy and safetensors beside it (scripts/fetch_python.py).
    $candidates.Add((Join-Path $script:Root 'python\python.exe'))
    foreach($registryPath in @('HKCU:\Software\Python\PythonCore\*\InstallPath','HKLM:\Software\Python\PythonCore\*\InstallPath')) {
        foreach($key in @(Get-Item -Path $registryPath -ErrorAction SilentlyContinue)) {
            # One odd key is skipped, not the window's start.
            try { $path=Get-RegistryPython $key; if($path) { $candidates.Add($path) } } catch { }
        }
    }
    foreach($name in @('python','python3')) { $cmd=Get-Command $name -CommandType Application -ErrorAction SilentlyContinue; if($cmd -and $cmd.Source -notlike '*\WindowsApps\*') { $candidates.Add($cmd.Source) } }
    if($env:APPDATA) {
        $uvRoot=Join-Path $env:APPDATA 'uv\python'
        if(Test-Path -LiteralPath $uvRoot) { foreach($item in @(Get-ChildItem -LiteralPath $uvRoot -Filter 'cpython-*-windows-x86_64-none' -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending)) { $candidates.Add((Join-Path $item.FullName 'python.exe')) } }
    }
    $saved=Read-Json (Join-Path $script:Root 'work\windows-profile.json')
    if($saved -and $saved.python -and (Test-Path -LiteralPath $saved.python -PathType Leaf)) { Apply-Profile $saved; return [string]$saved.python }
    foreach($candidate in $candidates) { try { if(Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate } } catch { } }
    return ''
}


# What this release is, from the release-metadata.json build_release.py writes; a checkout has
# none, and says its VERSION.
$script:Repository='https://github.com/Uzbekunknown/dlss-nr-on-intel'
$script:LatestRelease='https://api.github.com/repos/Uzbekunknown/dlss-nr-on-intel/releases/latest'
function Get-ReleaseInfo {
    $info=[ordered]@{version=''; commit=''; release=$false}
    try {
        $metadata=Join-Path $script:Root 'release-metadata.json'
        if(Test-Path -LiteralPath $metadata) {
            $values=Read-Json $metadata
            $info.version=[string]$values.version; $info.commit=[string]$values.source_commit; $info.release=$true
        } else {
            $file=Join-Path $script:Root 'VERSION'
            if(Test-Path -LiteralPath $file) { $info.version=([string](Get-Content -LiteralPath $file -TotalCount 1)).Trim() }
        }
    } catch { }
    return $info
}
# 1, 0 or -1 as version A comes after, with or before B, part by part as numbers: 0.0.10 after
# 0.0.9, and 0.0.2 after 0.0.1.3. A tag's leading v is not part of it. Anything else that is not
# a number throws, and a version that cannot be compared is never offered as newer.
function Compare-Version([string]$A,[string]$B) {
    $x=@(($A.Trim() -replace '^[vV]','').Split('.') | ForEach-Object { [int]::Parse($_) })
    $y=@(($B.Trim() -replace '^[vV]','').Split('.') | ForEach-Object { [int]::Parse($_) })
    for($i=0; $i -lt [Math]::Max($x.Count,$y.Count); $i++) {
        $p=$(if($i -lt $x.Count){$x[$i]}else{0}); $q=$(if($i -lt $y.Count){$y[$i]}else{0})
        if($p -ne $q) { return [Math]::Sign($p-$q) }
    }
    return 0
}
function Show-AboutVersion {
    $info=$script:ReleaseInfo
    if($info.release) {
        $build=$(if($info.commit){$info.commit.Substring(0,[Math]::Min(7,$info.commit.Length))}else{'?'})
        $script:Ui.AboutVersion.Text=[string]::Format((T 'AboutVersion'),$info.version,$build)
    } else { $script:Ui.AboutVersion.Text=[string]::Format((T 'AboutVersionDev'),$(if($info.version){$info.version}else{'?'})) }
}
function Set-UpdateText([string]$Key,[object[]]$Values=@()) {
    $script:UpdateKey=$Key; $script:UpdateValues=$Values
    $script:Ui.UpdateState.Text=[string]::Format((T $Key),[object[]]$Values)
}
function Save-UiPrefs {
    try {
        [IO.Directory]::CreateDirectory($script:Work) | Out-Null
        Write-Json $script:UiPrefs @{theme=$script:Theme; update_check=[bool]$script:Ui.UpdateAtStart.IsChecked; game_mode=$script:GameMode}
    } catch { }
}
function Show-UpdateBanner {
    $shown=[bool]$script:UpdateLatest
    $script:Ui.OpenUpdate.Visibility=$(if($shown){'Visible'}else{'Collapsed'})
    $script:Ui.UpdateBanner.Visibility=$(if($shown){'Visible'}else{'Collapsed'})
    if($shown) { $script:Ui.UpdateBanner.Content=[string]::Format((T 'UpdateBanner'),$script:UpdateLatest) }
}
# GitHub's latest release: when it is newer than this one the window says so at the top and in
# About, with its page to open. Only this repository's own pages are opened.
function Show-UpdateResult([string]$Latest,[string]$Url) {
    $newer=$false
    try { $newer=(Compare-Version $Latest $script:ReleaseInfo.version) -gt 0 } catch { }
    $script:UpdateUrl=$(if($Url -like ($script:Repository+'/*')){$Url}else{$script:Repository+'/releases'})
    $script:UpdateLatest=$(if($newer){$Latest.Trim() -replace '^[vV]',''}else{''})
    if($newer) { Set-UpdateText 'UpdateAvailable' @($script:UpdateLatest,$script:ReleaseInfo.version) }
    else { Set-UpdateText 'UpdateCurrent' @($script:ReleaseInfo.version) }
    Show-UpdateBanner
}
# At most once a day unless asked, and in the background: the window never waits for GitHub.
function Start-UpdateCheck([bool]$Manual) {
    if($script:UpdateTask) { return }
    if(-not $script:ReleaseInfo.release -or -not $script:ReleaseInfo.version) { Set-UpdateText 'UpdateUnknown'; return }
    if(-not $Manual) {
        if(-not $script:Ui.UpdateAtStart.IsChecked) { Set-UpdateText 'UpdateOff'; return }
        try {
            $last=Read-Json (Join-Path $script:Work 'update-check.json')
            $age=[DateTime]::UtcNow - [DateTime]::Parse([string]$last.checked_utc,[Globalization.CultureInfo]::InvariantCulture,[Globalization.DateTimeStyles]::AdjustToUniversal)
            if($age.TotalHours -ge 0 -and $age.TotalHours -lt 24 -and $last.latest) { Show-UpdateResult ([string]$last.latest) ([string]$last.url); return }
        } catch { }
    }
    Set-UpdateText 'UpdateChecking'
    try {
        Add-Type -AssemblyName System.Net.Http
        [Net.ServicePointManager]::SecurityProtocol=[Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
        $client=[Net.Http.HttpClient]::new()
        $client.Timeout=[TimeSpan]::FromSeconds(15)
        $null=$client.DefaultRequestHeaders.UserAgent.TryParseAdd('DLSS-NR-setup/'+$script:ReleaseInfo.version)
        $null=$client.DefaultRequestHeaders.Accept.TryParseAdd('application/vnd.github+json')
        $script:UpdateClient=$client
        $script:UpdateTask=$client.GetStringAsync($script:LatestRelease)
    } catch { Set-UpdateText 'UpdateFailed' @($_.Exception.Message) }
}
function Finish-UpdateCheck {
    $task=$script:UpdateTask; $script:UpdateTask=$null
    try {
        if($task.IsFaulted -or $task.IsCanceled) {
            Set-UpdateText 'UpdateFailed' @($(if($task.Exception){$task.Exception.GetBaseException().Message}else{'no answer in 15 s'}))
            return
        }
        $release=$task.Result | ConvertFrom-Json
        $latest=[string]$release.tag_name
        if(-not $latest) { throw 'GitHub named no release' }
        try {
            [IO.Directory]::CreateDirectory($script:Work) | Out-Null
            Write-Json (Join-Path $script:Work 'update-check.json') @{checked_utc=[DateTime]::UtcNow.ToString('o'); latest=$latest; url=[string]$release.html_url}
        } catch { }
        Show-UpdateResult $latest ([string]$release.html_url)
    } catch { Set-UpdateText 'UpdateFailed' @($_.Exception.Message) }
    finally { if($script:UpdateClient) { $script:UpdateClient.Dispose(); $script:UpdateClient=$null } }
}
$script:ReleaseInfo=Get-ReleaseInfo
$script:UpdateKey='UpdateNotChecked'; $script:UpdateValues=@(); $script:UpdateLatest=''; $script:UpdateUrl=''
$script:UpdateTask=$null; $script:UpdateClient=$null

try { $prefs=Read-Json $script:UiPrefs } catch { $prefs=$null }
$script:Ui.UpdateAtStart.IsChecked=-not ($prefs -and $prefs.update_check -eq $false)
Set-Theme $(if($prefs -and $prefs.theme -in @('light','dark')){[string]$prefs.theme}else{Get-SystemTheme})
if($prefs -and $prefs.game_mode -eq 'manual') { $script:Ui.ManualMode.IsChecked=$true; Set-GameMode 'manual' }
Set-Language $script:Language
if($SelfTest) {
    if($ControlSchema) {
        $schema=Read-Json $ControlSchema
        Apply-NrSettings $schema
        if($script:KnobUi.Count -ne 10) { throw 'Expected all ten Linux panel controls' }
        foreach($model in $schema.knobs) {
            $row=$script:KnobUi[[string]$model.name]
            if($model.kind -eq 'number' -and ($row.Slider.Minimum -ne $model.low -or $row.Slider.Maximum -ne $model.high -or $row.Slider.TickFrequency -ne $model.step)) { throw "Wrong slider range: $($model.name)" }
        }
        # The keyboard on a slider: an arrow is one step, Page Up five. The window is shown
        # off screen for it, since keys need a presentation source; the change is not kept.
        $script:Window.WindowStartupLocation='Manual'; $script:Window.Left=-20000; $script:Window.Top=-20000; $script:Window.ShowActivated=$false
        $script:Window.Show(); $script:Ui.Pages.SelectedItem=$script:Ui.ControlsTab; $script:Window.UpdateLayout()
        $row=$script:KnobUi['intensity']; $start=$row.Slider.Value
        $source=[Windows.PresentationSource]::FromVisual($row.Slider)
        foreach($key in 'Right','Right','PageUp','Left') {
            $press=[Windows.Input.KeyEventArgs]::new([Windows.Input.Keyboard]::PrimaryDevice,$source,0,[Windows.Input.Key]$key)
            $press.RoutedEvent=[Windows.Input.Keyboard]::KeyDownEvent
            $row.Slider.RaiseEvent($press)
        }
        $expected=$start+6*[double]$row.Model.step
        if([Math]::Abs($row.Slider.Value-$expected) -gt 1e-9) { throw "Slider keys gave $($row.Slider.Value), expected $expected" }
        Set-KnobDisplay 'intensity' $start; $script:PendingSettings=@{}
        $script:Window.Hide()
    }
    foreach($theme in 'dark','light') {
        Set-Theme $theme
        if($script:Window.Resources['Text'].Color.ToString() -ne $script:Themes[$theme].Text.Replace('#','#FF')) { throw "Theme $theme was not applied" }
    }
    # Not $language: names ignore case, and at script scope that is $script:Language itself.
    $autoLanguage=$script:Language
    $languages=@($script:Ui.Language.Items | ForEach-Object { [string]$_.Tag })
    if((($languages | Sort-Object) -join ',') -ne ((@($script:Strings.Keys) | Sort-Object) -join ',')) { throw 'The language list and the translations differ' }
    foreach($code in $languages) {
        foreach($key in $script:Strings.en.Keys) {
            if(-not $script:Strings[$code].ContainsKey($key) -or -not $script:Strings.en[$key] -or -not $script:Strings[$code][$key]) { throw "Incomplete translation ($code): $key" }
            if($code -ne 'ru' -and $script:Strings[$code][$key] -match '[А-Яа-яЁё]') { throw "Russian text in the $code translation: $key" }
        }
        if($script:Strings.en.Count -ne $script:Strings[$code].Count) { throw "Translation key counts differ ($code)" }
    }
    foreach($language in $languages) {
        Set-Language $language
        if($script:KnobUi.Count) {
            foreach($name in $script:KnobUi.Keys) { if($script:KnobUi[$name].Label.Text -notlike ((T ('Knob.'+$name))+'*')) { throw "Untranslated control $name" } }
            if($script:PendingSettings.Count) { throw 'Loading or changing language changed settings' }
        }
        foreach($binding in @($script:TextBindings,$script:ContentBindings,$script:HeaderBindings,$script:TipBindings)) {
            foreach($name in $binding.Keys) { if(-not (T $binding[$name])) { throw "Missing UI translation for $name" } }
        }
        Show-Status ([pscustomobject]@{trigger_exists=$true;processed=12;rejected=0;network_shape=@(320,320);fresh_frames=$true;counts_complete=$true})
        if($script:Ui.Toggle.Content -ne (T 'Disable') -or $script:Ui.RuntimeState.Text -notmatch '320×320') { throw 'Localized enabled status failed' }
        $dxFrame=[pscustomobject]@{width=768;height=432;seconds=0.044;ready_wait_ms=29;work_ms=15}
        Show-Status ([pscustomobject]@{processed=1;network_shape=@(768,448);last_frame=$dxFrame})
        if($script:Ui.FrameReadout.Text -notmatch '768×432.*768×448.*29.*15') { throw 'Missing DX12 wait or processing time' }
        Show-Status ([pscustomobject]@{processed=1;network_shape=@(768,448);last_frame=[pscustomobject]@{width=768;height=432;seconds=0.044}})
        if($script:Ui.FrameReadout.Text -notmatch '\b44\b') { throw 'Missing frame time for older daemons' }
        Show-Status ([pscustomobject]@{trigger_exists=$true;processed=0;rejected=0;fresh_frames=$false;game_elevated=$true;uac_enabled=$true})
        if($script:Ui.RuntimeState.Text -ne (T 'GameElevated')) { throw 'An elevated game was not said' }
        Show-Status ([pscustomobject]@{trigger_exists=$true;processed=0;rejected=0;fresh_frames=$false;game_elevated=$true;uac_enabled=$false})
        if($script:Ui.RuntimeState.Text -ne (T 'GameElevatedUacOff')) { throw 'An elevated game with UAC off was not said' }
        foreach($key in @($script:Strings[$language].Keys | Where-Object { $_ -like 'Warn.*' })) { $null=[string]::Format((T $key),'A.exe','B.exe') }
        $notes=@(Format-Warnings ([pscustomobject]@{warnings=@(
            [pscustomobject]@{name='vulkan_executable_other';detail='';values=@('DOOMx64.exe','DOOMx64vk.exe')},
            [pscustomobject]@{name='not_worded_here';detail='As the backend words it';values=@()})}))
        if($notes.Count -ne 2 -or $notes[0] -notmatch 'DOOMx64\.exe' -or $notes[0] -notmatch 'DOOMx64vk\.exe' -or $notes[1] -ne 'As the backend words it') { throw 'Warnings were not worded' }
        Show-Speed ([pscustomobject]@{device='Fixture GPU';preset='A, B';cases=@(
            [pscustomobject]@{preset='A';width=640;height=360;render_scale=0.4;network_ms=23;round_trip_ms=26.9},
            [pscustomobject]@{preset='A';width=1920;height=1080;render_scale=1.0;network_ms=384;round_trip_ms=408.6},
            [pscustomobject]@{preset='B';width=640;height=360;render_scale=0.4;network_ms=12;round_trip_ms=15.2})})
        $speed=$script:Ui.SpeedState.Text
        $missing=@('640×360','\b23\b','\b43\b','\b384\b','0\.4','1\.0','Fixture GPU, \w+ A\b','Fixture GPU, \w+ B\b','\b12\b','\b83\b' | Where-Object { $speed -notmatch $_ })
        if($missing.Count -or -not $speed.EndsWith((T 'SpeedNote'))) { throw "The speed test was not worded ($($missing -join ', ')): $speed" }
        if([regex]::Matches($speed,'Fixture GPU').Count -ne 2) { throw "Both networks were not shown apart: $speed" }
        # A result from before both were measured names its one network for all its cases.
        Show-Speed ([pscustomobject]@{device='Fixture GPU';preset='B';cases=@(
            [pscustomobject]@{width=640;height=360;render_scale=0.4;network_ms=23;round_trip_ms=26.9})})
        if($script:Ui.SpeedState.Text -notmatch 'Fixture GPU, \w+ B\b') { throw "A result from before lost its network: $($script:Ui.SpeedState.Text)" }
        # A result carrying a compute backend names it alongside the device and network.
        Show-Speed ([pscustomobject]@{device='Fixture GPU';preset='B';backend='opencl-fast';cases=@(
            [pscustomobject]@{width=640;height=360;render_scale=0.4;network_ms=23;round_trip_ms=26.9})})
        if($script:Ui.SpeedState.Text -notmatch [regex]::Escape((T 'SpeedBackend.opencl-fast'))) { throw "Speed test backend was not shown: $($script:Ui.SpeedState.Text)" }
        Show-Speed $null
        if($script:Ui.SpeedState.Text) { throw 'No speed test left words behind' }
        if($script:Ui.PythonPath.Visibility -ne 'Collapsed' -or $script:Ui.Dependencies.Visibility -ne 'Collapsed') { throw 'Python row or Prepare Python button remained visible' }
        # Frame pacing reaches the backend, a profile without it is every frame in step, and
        # neither a profile applied to the window nor a change during an action starts a save.
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;nr_async=$true;nr_every=3;gpu_image_path=$true;change_metric=$true;compute_backend='opencl-fast'})
        $sent=Profile-FromWindow
        if(-not $sent.nr_async -or $sent.nr_every -ne 3 -or -not $sent.gpu_image_path -or -not $sent.change_metric -or $sent.compute_backend -ne 'opencl-fast' -or $script:PacingDue) { throw 'Frame pacing, the GPU image choice, the change metric or compute backend did not reach the profile' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;opencl_xe2=$true})
        if((Profile-FromWindow).compute_backend -ne 'opencl') { throw 'Legacy opencl_xe2 profile did not map to compute_backend=opencl' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;nr_async=$true;nr_every=3;gpu_image_path=$true;change_metric=$true;compute_backend='opencl'})
        if($script:Ui.AsyncMode.IsEnabled -or $script:Ui.EveryFrame.IsEnabled) { throw 'The GPU image path left asynchronous mode or every Nth frame to choose' }
        Set-Busy $true; Set-Busy $false
        if($script:Ui.AsyncMode.IsEnabled -or $script:Ui.EveryFrame.IsEnabled) { throw 'An action''s end opened asynchronous mode or every Nth frame under the GPU image path' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true})
        $sent=Profile-FromWindow
        if($sent.nr_async -or $sent.nr_every -ne 1 -or $sent.gpu_image_path -or $sent.change_metric -or $sent.compute_backend -ne 'vulkan') { throw 'An older profile was not every frame, in step, with GPU image path, the change metric off and Vulkan backend' }
        foreach($item in $script:Ui.BackendChoice.Items) { if(-not $item.Content) { throw "Untranslated backend choice $($item.Tag)" } }
        if(-not $script:Ui.AsyncMode.IsEnabled -or -not $script:Ui.EveryFrame.IsEnabled) { throw 'Asynchronous mode or every Nth frame stayed greyed with the GPU image path off' }
        Set-Progress 'ChooseFiles'
        $script:ApplyingProfile=$true; Request-Pacing; $script:ApplyingProfile=$false
        if($script:PacingDue -or $script:ProgressKey -ne 'ChooseFiles') { throw 'Applying a profile asked to save frame pacing' }
        # The corner's frame graphs and the counter's place: the window carries both, and a
        # profile without them leaves the panel's own defaults - an absent `menu_graphs` means
        # the panel draws them, 1, and an absent `menu_counter` means the panel alone, 0. Both
        # match `load_settings` in the panel, which is what actually draws; they used to be 1
        # here for the counter, so a fresh install disagreed with itself and the first click on
        # either checkbox wrote a corner into the file. Applying a profile must not start a save
        # - the guard is what keeps the two from fighting.
        $script:Ui.GraphsCheck.IsChecked=$false
        $script:Ui.CounterCheck.IsChecked=$true; $script:Ui.CounterCorner.SelectedIndex=2
        $sent=Profile-FromWindow
        if($sent.menu_graphs -ne 0) { throw 'The graphs choice did not reach the profile' }
        if($sent.menu_counter -ne 3) { throw 'The counter place did not reach the profile' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;nr_async=$false;nr_every=1;gpu_image_path=$true;menu_graphs=1;menu_counter=4})
        if(-not $script:Ui.GraphsCheck.IsChecked) { throw 'A profile did not turn the corner graphs back on' }
        if($script:Ui.CounterCorner.SelectedIndex -ne 3) { throw 'A profile did not move the counter to the bottom right' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;nr_async=$false;nr_every=1;gpu_image_path=$true})
        if(-not $script:Ui.GraphsCheck.IsChecked) { throw 'A profile with no graphs key left the graphs unset' }
        if($script:Ui.CounterCheck.IsChecked) { throw 'A profile with no counter key put the counter in a corner' }
        $script:Busy=[pscustomobject]@{Action='check'}; Request-Pacing; $script:Busy=$null
        if(-not $script:PacingDue) { throw 'Frame pacing changed during an action was not kept for later' }
        # Free, it goes to the bridge at once: here with no Python behind the fixture's path.
        Request-Pacing
        if($script:PacingDue -or $script:ProgressKey -ne 'PythonMissing') { throw 'Frame pacing was not saved when free' }
        foreach($item in $script:Ui.EveryFrame.Items) { if(-not $item.Content) { throw 'Untranslated frame pacing choice' } }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_cache=$true})
        if(-not (Profile-FromWindow).nr_cache -or -not $script:Ui.EditCache.IsEnabled -or $script:PacingDue) { throw 'The DirectX 12 speed-up did not reach the profile, or was not offered' }
        if((Profile-FromWindow).nr_cache_fade -or -not $script:Ui.EditCacheFade.IsEnabled) { throw 'An older profile faded the speed-up in, or its fade was not offered with it on' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_cache=$true;nr_cache_fade=$true})
        if(-not (Profile-FromWindow).nr_cache_fade -or $script:PacingDue) { throw 'The speed-up''s fade did not reach the profile' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_cache=$false;nr_cache_fade=$true})
        if($script:Ui.EditCacheFade.IsEnabled) { throw 'The fade was offered with the speed-up off' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true})
        if((Profile-FromWindow).nr_cache -or $script:Ui.EditCache.IsEnabled) { throw 'An older profile had the speed-up on, or a Vulkan game was offered it' }
        if($script:Ui.EditCacheFade.IsEnabled) { throw 'A Vulkan game was offered the speed-up''s fade' }
        if(-not $script:Ui.EditCache.Content -or -not $script:Ui.EditCacheNote.Text) { throw 'Untranslated speed-up' }
        if(-not $script:Ui.EditCacheFade.Content -or -not $script:Ui.EditCacheFade.ToolTip) { throw 'Untranslated speed-up fade' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_dx12_async=$true;nr_dx12_async_lag=1})
        if(-not (Profile-FromWindow).nr_dx12_async -or (Profile-FromWindow).nr_dx12_async_lag -ne 1 -or -not $script:Ui.Dx12Async.IsEnabled -or -not $script:Ui.Dx12AsyncLag.IsEnabled -or $script:PacingDue) { throw 'DX12 async or max lag did not reach the profile, or was not offered' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_dx12_async=$false})
        if((Profile-FromWindow).nr_dx12_async_lag -ne 2 -or $script:Ui.Dx12AsyncLag.IsEnabled) { throw 'Older DX12 profile did not default max lag to 2, or lag stayed enabled with async off' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true})
        if($script:Ui.Dx12Async.IsEnabled -or $script:Ui.Dx12AsyncLag.IsEnabled) { throw 'A Vulkan game was offered DX12 async' }
        if(-not $script:Ui.Dx12Async.Content -or -not $script:Ui.Dx12AsyncNote.Text -or -not $script:Ui.Dx12AsyncLagLabel.Text) { throw 'Untranslated DX12 async' }
        foreach($item in $script:Ui.Dx12AsyncLag.Items) { if(-not $item.Content) { throw 'Untranslated DX12 async lag choice' } }
        # Where the network runs: inside the game for a profile that does not say, and a DirectX 12 choice.
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true})
        if(-not (Profile-FromWindow).nr_dx12_inproc -or -not $script:Ui.Dx12Inproc.IsEnabled) { throw 'An older DX12 profile did not run NR inside the game, or the choice was not offered' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_dx12_inproc=$false})
        if((Profile-FromWindow).nr_dx12_inproc -or $script:PacingDue) { throw 'NR in a process of its own did not reach the profile' }
        if(-not $script:Ui.Dx12Inproc.Content -or -not $script:Ui.Dx12Inproc.ToolTip) { throw 'Untranslated in-process choice' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true})
        if($script:Ui.Dx12Inproc.IsEnabled) { throw 'A Vulkan game was offered the in-process choice' }
        # Mutual exclusion: checking DX12 async clears EditCache and vice versa.
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_cache=$true;nr_dx12_async=$false})
        $script:Ui.Dx12Async.IsChecked=$true
        Select-Dx12Mode 'async'
        if([bool]$script:Ui.EditCache.IsChecked) { throw 'Checking DX12 async did not uncheck EditCache' }
        $script:Ui.EditCache.IsChecked=$true
        Select-Dx12Mode 'cache'
        if([bool]$script:Ui.Dx12Async.IsChecked) { throw 'Checking EditCache did not uncheck DX12 async' }
        # The network reaches the profile; a profile from before the presets runs A; one this
        # release has no weights for is not offered, and is not left chosen.
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true;preset='B'})
        if((Profile-FromWindow).preset -ne 'B' -or $script:PacingDue) { throw 'The network did not reach the profile' }
        Show-Presets ([pscustomobject]@{A=$true;B=$false})
        if((Profile-FromWindow).preset -ne 'A' -or $script:Ui.PresetB.IsEnabled -or $script:PacingDue) { throw 'A network without its weights stayed chosen or offered' }
        Show-Presets ([pscustomobject]@{A=$true;B=$true})
        if(-not $script:Ui.PresetB.IsEnabled) { throw 'Network B was not offered with its weights' }
        Apply-Profile ([pscustomobject]@{python='fixture';game_exe='fixture.exe';api='vulkan';disable_fossilize=$true})
        if((Profile-FromWindow).preset -ne 'A') { throw 'An older profile did not run network A' }
        Set-Busy $true
        if($script:Ui.PresetChoice.IsEnabled) { throw 'The network could be changed during an action' }
        Set-Busy $false
        foreach($item in $script:Ui.PresetChoice.Items) { if(-not $item.Content) { throw "Untranslated network choice $($item.Tag)" } }
        Set-Language $(if($language -eq 'en'){'ru'}else{'en'})
        if($script:Ui.Toggle.Content -ne (T 'Disable')) { throw 'Language switch changed the displayed effect state' }
        Show-Status ([pscustomobject]@{trigger_exists=$false;processed=12;rejected=1;fresh_frames=$false})
        if($script:Ui.Toggle.Content -ne (T 'Enable')) { throw 'Localized disabled status failed' }
        Set-Progress 'Loading.install'
        Set-RuntimeText 'StatusUnavailable'
        Set-Language $language
        if($script:Ui.Progress.Text -ne (T 'Loading.install') -or $script:Ui.RuntimeState.Text -ne (T 'StatusUnavailable')) { throw 'Dynamic messages did not switch languages' }
    }
    # ---- a pacing field the user did not touch defers to the profile on disk ----
    #
    # The panel writes both files while this window is open and nothing refreshes these controls,
    # so a request built from the controls alone would put a stale pacing back over the panel's.
    # `Merge-PacingFromProfile` is the decision, CALLED here rather than described here - an
    # earlier version of this check rebuilt the logic inline and passed with the function's guard
    # deleted.
    #
    # The request values have to be an ordered dictionary, because that is what
    # `Profile-FromWindow` returns and what the function's `[$key]=` assignment needs. A PSObject
    # throws there, and the first version of this block used one, so it proved nothing.
    # `& {`: a bare `{ }` is only a value, which PowerShell prints instead of running; so it ran
    # none of these checks from 10-23 to 11-22.
    & {
        # The window opened on async off / every 1; the panel moved it to async on / every 3.
        $last=[pscustomobject]@{nr_async=$false; nr_every=1; gpu_image_path=$false; preset='A'}
        $fresh=[pscustomobject]@{nr_async=$true; nr_every=3; gpu_image_path=$true; preset='B'}
        $shown=[ordered]@{nr_async=$false; nr_every=1; gpu_image_path=$false; preset='A'}
        $merged=Merge-PacingFromProfile $shown $last $fresh
        if(-not $merged.nr_async -or $merged.nr_every -ne 3 -or -not $merged.gpu_image_path -or $merged.preset -ne 'B') {
            throw 'An untouched pacing control did not take the profile on disk'
        }
        # And a control the user DID move keeps the user's choice: it differs from what the
        # controls were filled from, so it is the user's.
        $moved=[ordered]@{nr_async=$false; nr_every=2; gpu_image_path=$false; preset='A'}
        $merged=Merge-PacingFromProfile $moved $last $fresh
        if($merged.nr_every -ne 2) { throw 'A pacing control the user moved was overwritten' }
        # With no profile to read, the controls' own values stand - that is the old behaviour, and
        # it is better than discarding a request because a file could not be read.
        $merged=Merge-PacingFromProfile ([ordered]@{nr_async=$false; nr_every=2; gpu_image_path=$false; preset='A'}) $last $null
        if($merged.nr_every -ne 2) { throw 'A missing profile discarded the request' }
        # A key the window does not carry - the network - is taken from the file, because no
        # control here could have been moved.
        $noPreset=[ordered]@{nr_async=$false; nr_every=1; gpu_image_path=$false}
        $merged=Merge-PacingFromProfile $noPreset $last $fresh
        if($merged.preset -ne 'B') { throw 'A key the window does not carry was not taken from the file' }
        # A control moved and moved back in one sitting: both are changes. The save between them is
        # finished here as the timer finishes one, by `Finish-Bridge`.
        $start=[pscustomobject]@{python='fixture';game_exe='fixture.exe';api='d3d12';disable_fossilize=$true;nr_async=$false;nr_every=1;gpu_image_path=$true;compute_backend='vulkan';nr_dx12_async=$false;nr_dx12_async_lag=2;nr_dx12_inproc=$true}
        Apply-Profile $start
        $script:ApplyingProfile=$true
        $script:Ui.BackendChoice.SelectedItem=$script:Ui.BackendOpencl; $script:Ui.Dx12Inproc.IsChecked=$false
        $script:ApplyingProfile=$false
        $sent=Merge-PacingFromProfile (Profile-FromWindow) $script:LastProfile $start
        if($sent.compute_backend -ne 'opencl' -or $sent.nr_dx12_inproc) { throw 'A moved control did not go out' }
        $sent.nr_dx12_async=$true   # and meanwhile OptiScaler's NR tab turned async mode on
        $output=Join-Path ([IO.Path]::GetTempPath()) ('nr-selftest-'+[Guid]::NewGuid().ToString('N')+'.json')
        try {
            Write-Json $output ([ordered]@{ok=$true;applied=$true;profile=$sent})
            $process=[pscustomobject]@{ExitCode=0}; $process | Add-Member ScriptMethod WaitForExit { }
            Finish-Bridge ([pscustomobject]@{Process=$process;Action='pacing';Output=$output;Request='';Stdout='';Stderr=''}) $false
        } finally { Remove-Item -LiteralPath $output,($output+'.exit.txt') -ErrorAction SilentlyContinue }
        if(-not $script:Ui.Dx12Async.IsChecked) { throw 'The window did not take over what the save brought back' }
        $script:ApplyingProfile=$true
        $script:Ui.BackendChoice.SelectedItem=$script:Ui.BackendVulkan; $script:Ui.Dx12Inproc.IsChecked=$true
        $script:ApplyingProfile=$false
        $back=Merge-PacingFromProfile (Profile-FromWindow) $script:LastProfile ([pscustomobject]$sent)
        if($back.compute_backend -ne 'vulkan' -or -not $back.nr_dx12_inproc) { throw 'A control moved back in the same sitting was taken for untouched' }
        if(-not $back.nr_dx12_async) { throw 'A choice made in the game was sent back as it was before' }
    }
    # A registered Python's key: ExecutablePath first, else the folder's python.exe, a folder on a
    # drive that is gone included; with neither, or an empty folder, none, and nothing thrown (#55).
    $pythonKey={ param([hashtable]$Values) $key=[pscustomobject]@{Values=$Values}; $key | Add-Member ScriptMethod GetValue { param($Name) $this.Values[$Name] }; $key }
    if((Get-RegistryPython (& $pythonKey @{})) -ne '' -or (Get-RegistryPython (& $pythonKey @{''=''})) -ne '') { throw 'A Python key with no path named one' }
    if((Get-RegistryPython (& $pythonKey @{''='Q:\Gone\Python'})) -ne 'Q:\Gone\Python\python.exe') { throw "A Python key's folder was not used" }
    if((Get-RegistryPython (& $pythonKey @{''='C:\Py'; ExecutablePath='D:\Other\python.exe'})) -ne 'D:\Other\python.exe') { throw "A Python key's ExecutablePath was not used" }
    # Versions compare part by part as numbers, a tag's v aside, and one that is not numbers throws.
    if((Compare-Version 'v0.0.2' '0.0.1.3') -ne 1 -or (Compare-Version '0.0.10' '0.0.9') -ne 1 -or
       (Compare-Version '0.0.2' 'v0.0.2.0') -ne 0 -or (Compare-Version '0.0.1.3' '0.0.2') -ne -1) { throw 'Versions compare wrongly' }
    $threw=$false; try { $null=Compare-Version 'v0.0.3-beta' '0.0.2' } catch { $threw=$true }
    if(-not $threw) { throw 'A version that is not numbers was compared' }
    # A newer release is offered, at the top too, and only this repository's page opens; the same
    # one is not offered. No request is made here: the result is handed in.
    $kept=$script:ReleaseInfo
    $script:ReleaseInfo=[ordered]@{version='0.0.2'; commit='0123456789abcdef'; release=$true}
    Show-UpdateResult 'v0.0.3' 'https://example.com/elsewhere'
    if($script:Ui.UpdateBanner.Visibility -ne 'Visible' -or $script:UpdateUrl -ne ($script:Repository+'/releases')) { throw 'A newer release was not offered, or another site would open' }
    Show-UpdateResult 'v0.0.2' ($script:Repository+'/releases/tag/v0.0.2')
    if($script:Ui.UpdateBanner.Visibility -ne 'Collapsed' -or $script:UpdateUrl -ne ($script:Repository+'/releases/tag/v0.0.2')) { throw 'The same version was offered as an update' }
    Show-AboutVersion
    if($script:Ui.AboutVersion.Text -notmatch '0\.0\.2' -or $script:Ui.AboutVersion.Text -notmatch '0123456') { throw 'About does not show the version and build' }
    $script:ReleaseInfo=$kept
    # The list of games, from a result as game_library.py gives one: a row for each game with its
    # labels, NR's way first, and a choice that fills in the executable and the API.
    Set-Language 'en'
    $way={ param($Api,$Exe,$Via) [pscustomobject]@{api=$Api; exe=$Exe; via=$Via} }
    $hogwartsExe='C:\G\HL\Phoenix\Binaries\Win64\HogwartsLegacy.exe'
    $script:GameResult=[pscustomobject]@{ok=$true; games=@(
        [pscustomobject]@{name='Hogwarts Legacy'; source='epic'; folder='C:\G\HL'; exe=$hogwartsExe; icon=''; arch='x64'; engine='unreal'
            apis=@('dx12','dx11'); upscalers=@('xess','fsr31'); optiscaler=$false; anticheat=@(); installed=$true; protected=$false; reason=''
            ways=@((& $way 'd3d12' $hogwartsExe 'xess'),(& $way 'dxvk' $hogwartsExe 'dx11'))},
        [pscustomobject]@{name='DOOM'; source='steam'; folder='C:\G\DOOM'; exe='C:\G\DOOM\DOOMx64.exe'; icon=''; arch='x64'; engine=''
            apis=@('vk','gl'); upscalers=@(); optiscaler=$false; anticheat=@(); installed=$false; protected=$false; reason=''
            ways=@(,(& $way 'vulkan' 'C:\G\DOOM\DOOMx64vk.exe' 'vk'))},
        [pscustomobject]@{name='Geometry Dash'; source='steam'; folder='C:\G\GD'; exe='C:\G\GD\GeometryDash.exe'; icon=''; arch='x64'; engine=''
            apis=@('gl'); upscalers=@(); optiscaler=$false; anticheat=@('eac'); installed=$false; protected=$false; reason='opengl'; ways=@()})}
    $script:Ui.GamePath.Text=''
    Show-Games
    if($script:Ui.GameList.Items.Count -ne 3 -or $script:Ui.LibraryNote.Text -ne [string]::Format((T 'Library.found'),3,2)) { throw 'The games were not listed' }
    $labels=@($script:GameItems[0].Badges | ForEach-Object { $_.Text+':'+$_.Kind }) -join ','
    if($labels -ne ('DX12:way,DX11:api,XeSS:upscaler,FSR 3.1:upscaler,'+(T 'Badge.installed')+':good')) { throw "Hogwarts' labels: $labels" }
    if($script:GameItems[2].NoteKind -ne 'bad' -or $script:GameItems[2].Note -ne (T 'Reason.opengl') -or
       @($script:GameItems[2].Badges | Where-Object { $_.Kind -eq 'warn' }).Count -ne 1) { throw 'An OpenGL game with anti-cheat was not said' }
    if($script:GameItems[1].Note -ne ((T 'Way.vulkan')+' · DOOMx64vk.exe')) { throw "DOOM's Vulkan build was not named: $($script:GameItems[1].Note)" }
    Select-LibraryGame $script:GameItems[1]
    if($script:Ui.GamePath.Text -ne 'C:\G\DOOM\DOOMx64vk.exe' -or $script:Ui.Api.SelectedIndex -ne 0) { throw "Choosing DOOM did not fill in its Vulkan build" }
    Select-LibraryGame $script:GameItems[0]
    if($script:Ui.GamePath.Text -ne $hogwartsExe -or $script:Ui.Api.SelectedIndex -ne 2 -or $script:Ui.ApiNote.Text -ne (T 'ApiNote.d3d12.xess')) { throw 'Choosing Hogwarts did not fill in DirectX 12' }
    $script:FillingGame=$true; $script:Ui.Api.SelectedIndex=1; $script:FillingGame=$false; Follow-ApiChoice
    if($script:Ui.GamePath.Text -ne $hogwartsExe -or $script:Ui.ApiNote.Text -ne [string]::Format((T 'ApiNote.dxvk'),'DirectX 11')) { throw 'DXVK for a game with DirectX 12 was not explained' }
    $script:Ui.GameSearch.Text='doom'; Update-GameView
    if($script:Ui.GameList.Items.Count -ne 1) { throw 'The search did not filter the games' }
    $script:Ui.GameSearch.Text=''; $script:Ui.OnlyNr.IsChecked=$true; Update-GameView
    if($script:Ui.GameList.Items.Count -ne 2) { throw 'Only games NR runs in did not hide the OpenGL game' }
    $script:Ui.OnlyNr.IsChecked=$false
    if($script:Ui.GameSource.Items.Count -ne 3) { throw 'The launchers were not offered with their counts' }
    $script:Ui.GameSource.SelectedItem=@($script:Ui.GameSource.Items | Where-Object { [string]$_.Tag -eq 'steam' })[0]; Update-GameView
    if($script:Ui.GameList.Items.Count -ne 2) { throw 'The launcher filter did not filter the games' }
    foreach($language in $languages) {
        Set-Language $language
        if(@($script:GameItems).Count -ne 3 -or $script:GameItems[2].Note -ne (T 'Reason.opengl') -or [string]$script:Ui.GameSource.SelectedItem.Tag -ne 'steam') { throw "The list was not kept in $language" }
    }
    $script:GameResult.games+=[pscustomobject]@{name='Mortal Kombat Komplete'; source='other'; folder='C:\G\MKKE'; exe='C:\G\MKKE\MKKE.exe'; icon=''; arch='x86'
        engine=''; apis=@('dx12','dx9'); upscalers=@('xess'); optiscaler=$false; anticheat=@(); installed=$true; nr_update=$true; nr_version='0.0.1'; nr_api='dxvk'
        nr_exe='C:\G\MKKE\MKKE.exe'; protected=$false; reason=''; ways=@((& $way 'd3d12' 'C:\G\MKKE\MKKE_DX12.exe' 'xess'),(& $way 'dxvk' 'C:\G\MKKE\MKKE.exe' 'dx9'))}
    Show-Games
    $old=@($script:GameItems | Where-Object { $_.Name -eq 'Mortal Kombat Komplete' })[0]
    $chip=@($old.Badges | Where-Object { $_.Kind -eq 'warn' })[0]
    if($chip.Text -ne (T 'Badge.update') -or $chip.Tip -ne [string]::Format((T 'Tip.update'),'0.0.1')) { throw 'NR from an older release was not labelled' }
    Select-LibraryGame $old
    if($script:Ui.Install.Content -ne (T 'UpdateNr') -or $script:Ui.GamePath.Text -ne 'C:\G\MKKE\MKKE.exe' -or $script:Ui.Api.SelectedIndex -ne 1 -or
       $script:Ui.ApiNote.Text -notlike ('*'+[string]::Format((T 'ApiNote.update'),'0.0.1'))) { throw 'Choosing a game with older NR did not offer Update NR' }
    $confirmation=Format-InstallConfirmation ([pscustomobject]@{plan=[pscustomobject]@{destination='C:\G\MKKE\dlss-nr'; aside=@('d3d9.dll'); update=[pscustomobject]@{version='0.0.1'}}
        warnings=@([pscustomobject]@{name='nr_update'; detail=''; values=@('0.0.1')},[pscustomobject]@{name='anticheat'; detail=''; values=@('EasyAntiCheat')})})
    foreach($part in @([string]::Format((T 'Confirm.update'),'Mortal Kombat Komplete'),'C:\G\MKKE\dlss-nr','d3d9.dll',[string]::Format((T 'Warn.nr_update'),'0.0.1'),
                       [string]::Format((T 'Warn.anticheat'),'EasyAntiCheat'),[string]::Format((T 'Way.dxvk'),'DirectX 9').Substring(4))) {
        if(-not $confirmation.Contains($part)) { throw "The confirmation does not say: $part" }
    }
    Select-LibraryGame $script:GameItems[0]
    if($script:Ui.Install.Content -ne (T 'Install')) { throw 'Install NR did not come back for a game without older NR' }
    $optiGame=[pscustomobject]@{name='OptiScaler Game'; source='steam'; folder='C:\G\Opti'; exe='C:\G\Opti\Game.exe'; icon=''; arch='x64'
        engine=''; apis=@('dx12'); upscalers=@(); optiscaler=$true; anticheat=@(); installed=$false; protected=$false; reason=''
        ways=@(,(& $way 'd3d12' 'C:\G\Opti\Game.exe' 'optiscaler_plugin'))}
    $optiItem=New-GameItem $optiGame
    if($optiItem.Note -ne (T 'Way.d3d12.optiscaler_plugin')) { throw "OptiScaler plugin way not formatted: $($optiItem.Note)" }
    Select-LibraryGame $optiItem
    if($script:Ui.Api.SelectedIndex -ne 2 -or $script:Ui.ApiNote.Text -ne (T 'ApiNote.d3d12.optiscaler_plugin')) { throw 'Choosing an OptiScaler v10 plugin game did not explain the plugin' }
    $optiWarn=@(Format-Warnings ([pscustomobject]@{warnings=@([pscustomobject]@{name='optiscaler_plugin'; detail=''; values=@('C:\G\Opti\OptiScaler\plugins')})}))
    if($optiWarn.Count -ne 1 -or -not $optiWarn[0].Contains('C:\G\Opti\OptiScaler\plugins')) { throw 'OptiScaler plugin warning did not format' }
    Select-LibraryGame $script:GameItems[0]
    # Install NR runs the check first and installs only on the player's word, after saying what it
    # will do; a failed check offers nothing, and a Python without its packages is Install NR's to
    # prepare. The check's result is handed in as a finished job's.
    $flow=Join-Path ([IO.Path]::GetTempPath()) ('nr-setup-selftest-'+[Guid]::NewGuid().ToString('N'))
    [IO.Directory]::CreateDirectory($flow) | Out-Null
    try {
        function Confirm-Install($Value) { $script:ConfirmSeen=$Value; return $script:ConfirmAnswer }
        $finished=[Diagnostics.Process]::Start('cmd.exe','/c exit 0'); $finished.WaitForExit()
        $job=[pscustomobject]@{Process=$finished; Action='check'; Output=(Join-Path $flow 'result.json'); Request=''; Stdout=''; Stderr=''; Started=[DateTime]::UtcNow}
        $checked={ param($Failed) [ordered]@{ok=-not $Failed; action='check'; warnings=@(); plan=[ordered]@{destination='C:\G\dlss-nr'; aside=@(); update=$null}
            checks=@([ordered]@{name='game_files'; ok=$true; detail=''}) + @($Failed | Where-Object { $_ } | ForEach-Object { [ordered]@{name=$_; ok=$false; detail='fixture'} })} }
        foreach($case in @(@($null,$true,$true), @($null,$false,$false), @('game_folder_writable',$true,$false), @('python_packages',$true,$true))) {
            Write-Json $job.Output (& $checked $case[0])
            $script:ConfirmAnswer=$case[1]; $script:ConfirmSeen=$null; $script:InstallAfterCheck=$true; $script:InstallDue=$false; $script:Busy=$job
            Finish-Bridge $job $false
            if($script:InstallDue -ne $case[2] -or $script:InstallAfterCheck) { throw "Install NR after its check went wrong: failed $($case[0]), answer $($case[1])" }
            if(($case[0] -eq 'game_folder_writable') -ne (-not $script:ConfirmSeen)) { throw 'A failed check offered to install, or a passed one asked nothing' }
        }
        # The last case's own words stay: the packages Install NR prepares.
        if($script:ProgressKey -ne 'PackagesLater') { throw "The check's own result was not shown: $($script:ProgressKey)" }
        $script:InstallDue=$false
        Write-Json $job.Output ([ordered]@{ok=$true; action='install'; warnings=@(); profile=$null})
        $job.Action='install'; $script:Busy=$job; $script:GamesDue=$false
        Finish-Bridge $job $false
        if(-not $script:GamesDue) { throw 'Install NR did not ask for the list of games again' }
        $script:GamesDue=$false
    } finally { Remove-Item -LiteralPath $flow -Recurse -Force -ErrorAction SilentlyContinue }
    $script:Ui.GamePath.Text='C:\Other\game.exe'
    $script:SelectedGame=$null; Show-Games
    if($script:Ui.GameList.SelectedItem -or $script:Ui.ApiNote.Visibility -ne 'Collapsed' -or $script:Ui.Install.Content -ne (T 'Install')) { throw 'An executable from elsewhere still chose a listed game' }
    $script:GameResult=$null; $script:GameItems=@(); $script:Ui.GameList.ItemsSource=$null; $script:Ui.GameSource.Items.Clear()
    $script:Ui.GamePath.Text=''; $script:Ui.Api.SelectedIndex=0; Update-ApiNote
    Set-Language $autoLanguage
    if((Test-Path -LiteralPath (Join-Path $script:Root 'nr-setup.ico')) -and -not $script:Window.Icon) { throw 'The release has an icon and the window does not show it' }
    Write-Output ('WPF layout loaded; '+$script:Ui.Count+' named controls; '+$script:KnobUi.Count+' live NR controls. '+($languages -join '/').ToUpper()+' coverage: '+$script:Strings.en.Count+' keys; automatic language: '+$autoLanguage+'.')
    exit 0
}
$script:Ui.Language.Add_SelectionChanged({
    if(-not $script:ChangingLanguage -and $script:Ui.Language.SelectedItem) { Set-Language ([string]$script:Ui.Language.SelectedItem.Tag) }
})

$script:Ui.BrowseDll.Add_Click({ Pick-File (T 'PickDll') (T 'DllFilter') $script:Ui.DllPath })
$script:Ui.BrowseGame.Add_Click({ Pick-File (T 'PickGame') (T 'GameFilter') $script:Ui.GamePath })
$script:Ui.LibraryMode.Add_Checked({ Set-GameMode 'library'; Save-UiPrefs })
$script:Ui.ManualMode.Add_Checked({ Set-GameMode 'manual'; Save-UiPrefs })
$script:Ui.RefreshGames.Add_Click({ Start-Games $true })
$script:Ui.GameList.Add_SelectionChanged({ if(-not $script:LoadingGames -and $script:Ui.GameList.SelectedItem) { Select-LibraryGame $script:Ui.GameList.SelectedItem } })
$script:Ui.GameSearch.Add_TextChanged({ $script:Ui.SearchHint.Visibility=$(if($script:Ui.GameSearch.Text){'Collapsed'}else{'Visible'}); Update-GameView })
$script:Ui.GameSource.Add_SelectionChanged({ if(-not $script:LoadingGames) { Update-GameView } })
$script:Ui.OnlyNr.Add_Checked({ Update-GameView })
$script:Ui.OnlyNr.Add_Unchecked({ Update-GameView })
# An executable typed or browsed to is not the game chosen in the list any more.
$script:Ui.GamePath.Add_TextChanged({
    if($script:FillingGame -or -not $script:SelectedGame -or (Test-GameExe $script:SelectedGame $script:Ui.GamePath.Text.Trim())) { return }
    $script:SelectedGame=$null
    $script:LoadingGames=$true
    try { $script:Ui.GameList.SelectedItem=$null } finally { $script:LoadingGames=$false }
    Update-ApiNote
    Update-InstallButton
})
$script:Ui.BrowsePython.Add_Click({ Pick-File (T 'PickPython') (T 'PythonFilter') $script:Ui.PythonPath })
$script:Ui.GetPython.Add_Click({ Start-Process 'https://www.python.org/downloads/windows/' })
$script:Ui.FindPython.Add_Click({ $script:BootPython=Find-BootPython; if($script:BootPython) { Start-Bridge 'discover' } else { Set-Progress 'PythonMissing' } })
$script:Ui.Check.Add_Click({ Start-Bridge 'check' })
$script:Ui.Dependencies.Add_Click({ Start-Bridge 'dependencies' })
$script:Ui.Install.Add_Click({ $script:InstallAfterCheck=$true; Start-Bridge 'check' })
$script:Ui.Uninstall.Add_Click({
    if([Windows.MessageBox]::Show($script:Window,(T 'UninstallConfirm'),(T 'Uninstall'),'OKCancel','Question') -eq 'OK') { Start-Bridge 'uninstall' }
})
$script:Ui.Launch.Add_Click({ Start-Bridge 'launch' })
# No network named: the backend measures every one this release carries, A first, so a tester's
# report holds both where B is here.
$script:Ui.SpeedTest.Add_Click({ Start-Bridge 'speedtest' })
$script:Ui.Toggle.Add_Click({ $action=$(if($script:Ui.Toggle.Content -eq (T 'Disable')){'off'}else{'on'}); Start-Bridge $action })
$script:Ui.ControlsToggle.Add_Click({ $action=$(if($script:Ui.ControlsToggle.Content -eq (T 'Disable')){'off'}else{'on'}); Start-Bridge $action })
$script:Ui.ControlsLaunch.Add_Click({ Start-Bridge 'launch' })
$script:Ui.ResetSettings.Add_Click({ Reset-NrSettings })
# Checked and Unchecked rather than Click: UI Automation's Toggle, which screen readers use,
# changes the box without a click.
$script:Ui.AsyncMode.Add_Checked({ Request-Pacing })
$script:Ui.AsyncMode.Add_Unchecked({ Request-Pacing })
$script:Ui.GpuImagePath.Add_Checked({ Update-PacingState; Request-Pacing })
$script:Ui.GpuImagePath.Add_Unchecked({ Update-PacingState; Request-Pacing })
# The change metric is read by the daemon when the game starts it, so it is saved as the pacing is.
$script:Ui.ChangeMetric.Add_Checked({ Request-Pacing })
$script:Ui.ChangeMetric.Add_Unchecked({ Request-Pacing })
$script:Ui.BackendChoice.Add_SelectionChanged({ Request-Pacing })
$script:Ui.EveryFrame.Add_SelectionChanged({ Request-Pacing })
$script:Ui.EditCache.Add_Checked({ Select-Dx12Mode 'cache' })
$script:Ui.EditCache.Add_Unchecked({ Update-PacingState; Request-Pacing })
$script:Ui.EditCacheFade.Add_Checked({ Request-Pacing })
$script:Ui.EditCacheFade.Add_Unchecked({ Request-Pacing })
$script:Ui.Dx12Async.Add_Checked({ Select-Dx12Mode 'async' })
$script:Ui.Dx12Async.Add_Unchecked({ Update-PacingState; Request-Pacing })
$script:Ui.Dx12Inproc.Add_Checked({ Request-Pacing })
$script:Ui.Dx12Inproc.Add_Unchecked({ Request-Pacing })
$script:Ui.Dx12AsyncLag.Add_SelectionChanged({ if(-not $script:ApplyingProfile) { Request-Pacing } })
$script:Ui.Api.Add_SelectionChanged({ Update-PacingState; if(-not $script:FillingGame) { Follow-ApiChoice } })
$script:Ui.PresetChoice.Add_SelectionChanged({ Request-Pacing 'preset' })
# The corner's frame graphs: a panel preference, so it goes to the settings file rather than to
# the launch profile, and it is saved as soon as it is chosen - there is no "apply" for it, and a
# choice that only took effect after a Save would read as one that did nothing.
$script:Ui.GraphsCheck.Add_Checked({ if(-not $script:ApplyingProfile) { Save-PanelGraphs } })
$script:Ui.GraphsCheck.Add_Unchecked({ if(-not $script:ApplyingProfile) { Save-PanelGraphs } })
$script:Ui.CounterCheck.Add_Checked({ if(-not $script:ApplyingProfile) { Save-PanelGraphs } })
$script:Ui.CounterCheck.Add_Unchecked({ if(-not $script:ApplyingProfile) { Save-PanelGraphs } })
$script:Ui.CounterCheck.Add_Checked({ $script:Ui.CounterCorner.IsEnabled = [bool]$script:Ui.CounterCheck.IsChecked })
$script:Ui.CounterCheck.Add_Unchecked({ $script:Ui.CounterCorner.IsEnabled = $false })
$script:Ui.CounterCorner.Add_SelectionChanged({ if(-not $script:ApplyingProfile -and $script:Ui.CounterCheck.IsChecked) { Save-PanelGraphs } })
$script:Ui.Theme.Add_Click({
    Set-Theme $(if($script:Theme -eq 'dark'){'light'}else{'dark'})
    Save-UiPrefs
})
$script:Ui.OpenRepository.Add_Click({ Start-Process $script:Repository })
$script:Ui.OpenReleases.Add_Click({ Start-Process ($script:Repository+'/releases') })
$script:Ui.OpenIssues.Add_Click({ Start-Process ($script:Repository+'/issues/new/choose') })
$script:Ui.CheckUpdates.Add_Click({ Start-UpdateCheck $true })
$script:Ui.OpenUpdate.Add_Click({ if($script:UpdateUrl) { Start-Process $script:UpdateUrl } })
$script:Ui.UpdateBanner.Add_Click({ $script:Ui.Pages.SelectedItem=$script:Ui.AboutTab })
$script:Ui.UpdateAtStart.Add_Checked({ Save-UiPrefs })
$script:Ui.UpdateAtStart.Add_Unchecked({ Save-UiPrefs; if(-not $script:UpdateTask -and -not $script:UpdateLatest) { Set-UpdateText 'UpdateOff' } })
$script:Window.Add_SourceInitialized({ Set-TitleBar })
$script:Ui.Report.Add_Click({
    $dialog=[Microsoft.Win32.SaveFileDialog]::new(); $dialog.Title=T 'ReportTitle'; $dialog.Filter=T 'ReportFilter'; $dialog.FileName='DLSS-NR-report.json'
    if($dialog.ShowDialog($script:Window)) { Start-Bridge 'report' $dialog.FileName }
})
$script:Timer=[Windows.Threading.DispatcherTimer]::new(); $script:Timer.Interval=[TimeSpan]::FromMilliseconds(500)
$script:Timer.Add_Tick({
    try {
        if($script:UpdateTask -and $script:UpdateTask.IsCompleted) { Finish-UpdateCheck }
        if($script:Busy -and $script:Busy.Process.HasExited) { Finish-Bridge $script:Busy $false }
        if($script:StatusJob -and $script:StatusJob.Process.HasExited) { Finish-Bridge $script:StatusJob $true }
        if($script:GamesJob -and $script:GamesJob.Process.HasExited) { Finish-Games $script:GamesJob }
        if($script:GamesDue -and -not $script:GamesJob) { $script:GamesDue=$false; Start-Games $false }
        if(-not $script:Busy -and $script:InstallDue) { $script:InstallDue=$false; Start-Bridge 'install' }
        if(-not $script:Busy -and $script:SettingsReload) { $script:SettingsReload=$false; Start-Bridge 'settings' }
        if(-not $script:Busy -and -not $script:SettingsReload -and $script:SpeedTestDue) { $script:SpeedTestDue=$false; Start-Bridge 'speedtest' }
        if(-not $script:Busy -and $script:PacingDue) { Request-Pacing $script:PacingDue }
        if(-not $script:Busy -and $script:PendingSettings.Count -and [DateTime]::UtcNow -ge $script:SettingsDue) {
            $dragging=$false
            foreach($row in $script:KnobUi.Values) { if($row.Slider -and $row.Slider.IsMouseCaptureWithin) { $dragging=$true; break } }
            if(-not $dragging) { Save-NrSettings }
        }
        $script:TickCount++
        # Status every 5 s while the window is in front, and at once when it comes back. Each
        # check starts Python, and behind a running game nobody reads the answer. A window that
        # never had the foreground counts itself active, so minimised is checked as well.
        $due=$script:StatusDue -or $script:TickCount % 10 -eq 0
        $front=$script:Window.IsActive -and $script:Window.WindowState -ne 'Minimized'
        if($due -and $front -and -not $script:Busy -and -not $script:StatusJob -and $script:Ui.GamePath.Text -and $script:Ui.PythonPath.Text) { $script:StatusDue=$false; Start-Bridge 'status' '' $true }
    } catch { $script:Ui.Details.Text=$_.Exception.Message; Restore-SettingsFailure $script:Busy; $script:Busy=$null; $script:StatusJob=$null; Set-Busy $false; Set-Progress 'ActionFailed' }
})
$script:Window.Add_Closing({
    param($sender,$eventArgs)
    Commit-FocusedKnob
    if($script:Busy) { $eventArgs.Cancel=$true; Set-Progress 'BusyClose' }
    elseif($script:PendingSettings.Count -and $script:SettingsStateKey -ne 'SettingsFailed') { $eventArgs.Cancel=$true; Save-NrSettings; Set-Progress 'BusyClose' }
    elseif($script:PendingSettings.Count) { $eventArgs.Cancel=([Windows.MessageBox]::Show($script:Window,(T 'UnsavedClose'),(T 'Title'),'YesNo','Warning') -ne 'Yes') }
})
$script:Window.Add_Closed({ $script:Timer.Stop() })
$script:Window.Add_Activated({ $script:StatusDue=$true })
$script:Window.Add_StateChanged({ if($script:Window.WindowState -ne 'Minimized') { $script:StatusDue=$true } })
$script:Window.Add_ContentRendered({
    if(-not $script:Ready) {
        $script:Ready=$true
        # An error here leaves ShowDialog and closes the window with no word in it (#55): it is
        # shown in the window instead, as the timer's are.
        try {
            $script:BootPython=Find-BootPython
            if($script:BootPython) { if(-not $script:Ui.PythonPath.Text) { $script:Ui.PythonPath.Text=$script:BootPython }; Start-Bridge 'discover' }
            else { Set-Progress 'PythonMissing' }
            Start-UpdateCheck $false
        } catch { $script:Ui.Details.Text=$_.Exception.Message; Set-Progress 'ActionFailed' }
    }
})
$script:Timer.Start()
$null=$script:Window.ShowDialog()
