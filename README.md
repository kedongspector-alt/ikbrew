# Brew (ikbrew)

An experiment: a second iOS userspace inside an ordinary, sideloaded iOS app. Brew
loads the phone's own `dyld` and shared cache once more, runs programs in it as
threads, and answers their system calls itself.

It contains no Apple software and does not decrypt any. It is not affiliated with or
endorsed by Apple.

## Building

GitHub Actions builds `Brew.ipa` on every push (`.github/workflows/build.yml`);
`codemagic.yaml` is the same build for Codemagic. The app needs JIT, for example from
StikDebug.

## License

Copyright (C) 2026 the Brew authors.

Brew is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version. It comes without any warranty. See
[LICENSE](LICENSE).

## Credits

`iokit.cpp` is based on [iDroid](https://github.com/tiann/iDroid), copyright its authors,
GPL-3.0-or-later, from commit `e4d1fbb728fe6088b3da46c5a767616730c32046`. The file says
what was taken and what was changed. Brew is a separate project: iDroid's authors did not
make, test or endorse it, and the name "iDroid" is theirs.
