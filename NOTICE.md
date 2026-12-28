# Notices

Conduit as a whole is licensed under the GNU General Public License v3.0 or later (see [LICENSE](LICENSE)).
It contains code from the projects below; their notices are kept here as their licences require.

## SkryimMCM / SkyLink AI (jarvann)

https://github.com/jarvann/SkryimMCM. The original project Conduit is forked from. Its original MCP server and plugin
code were released under the MIT License:

> MIT License
>
> Copyright (c) 2026 Jarvann (Cory Loriot)
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of
> the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
> COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

Later SkyLink releases license their SKSE plugin under GPL-3.0-or-later. Code ported from those releases (marked in
the source with the upstream release and its BUG/FEAT number, e.g. `ScriptStats`) is used under that licence, which is
why Conduit as a whole is GPL-3.0-or-later.

## ConsoleUtilSSE (VersuchDrei)

https://github.com/VersuchDrei/ConsoleUtilSSE. Conduit's console command execution follows its approach. The project is
now GPL-3.0-or-later; its earlier releases were MIT.

## Mesh Reload Framework (hakasapl)

https://github.com/hakasapl/MeshReloadFramework, GPL-3.0. The loaded-models tools follow its idea; the code here is an
independent implementation.

## Champollion (Orvid, and earlier authors)

https://github.com/Orvid/Champollion, LGPL-3.0. Its published description of the compiled Papyrus format (opcodes and their
number of arguments) was the reference for `plugin/src/PexProbe.h`; no code of it is included.

## Where Is It (uniwars)

https://www.nexusmods.com/skyrimspecialedition/mods/202945, GPL-3.0-or-later, Copyright (C) 2026 uniwars. The code in
`plugin/src/whereisit/` is its item index, adapted to run without its window; the notices are kept in the files.

## CommonLibSSE-NG (CharmedBaryon)

https://github.com/CharmedBaryon/CommonLibSSE-NG, MIT (Copyright (c) 2018 Ryan-rsm-McKenzie and contributors). Not
included in this repository: it is fetched at build time (see README). A binary built from Conduit links it and must
carry its licence notice.
