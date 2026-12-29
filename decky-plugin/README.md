# KytyPS5-Native Decky Plugin

Steam Gaming Mode plugin for managing KytyPS5-Native kernel settings, updates, per-game overrides (including APR look-ahead and workers), and Steam shortcuts on AMD BC-250.

## Installation

### Option 1: Install from a prebuilt ZIP (recommended)
1. Install Decky Loader in Steam Gaming Mode and enable **Developer Mode** in Decky settings.
2. Download or build the `kytyps5-native-decky` plugin ZIP.
3. In Gaming Mode, open **Quick Access (`...`) -> Decky -> Settings (gear) -> Developer -> Install Plugin from ZIP** and select the ZIP file.

### Option 2: Build and install from source
```bash
cd decky-plugin
pnpm install
pnpm run build
sudo mkdir -p ~/homebrew/plugins/KytyPS5-Native
sudo cp -r dist main.py package.json plugin.json ~/homebrew/plugins/KytyPS5-Native/
sudo systemctl restart plugin_loader
```
