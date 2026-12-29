# Bachata Vocal EQ Pro
## Obtener el plugin sin instalar nada
1. Cree un repositorio en GitHub y suba TODO el contenido de esta carpeta (incluida .github).
2. Pestaña Actions > "Compilar plugin" > Run workflow.
3. Descargue el artefacto de Windows o macOS.
## Compilar en su PC (CMake, Git y Visual Studio 2022 o Xcode)
    cmake -B build
    cmake --build build --config Release
## Instalar
- Windows: copie el .vst3 a C:\Program Files\Common Files\VST3
- Mac: .vst3 a /Library/Audio/Plug-Ins/VST3 y .component a /Library/Audio/Plug-Ins/Components
En FL Studio: Options > Manage plugins > Find installed plugins.
