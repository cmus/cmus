You can remove these packages since you have already finished building and installing cmus. However, there is one crucial warning:

cmus is a dynamically linked program. This means it still needs the libraries (.so files) to run, even though it no longer needs the
development headers (-dev files) that you used to compile it.

The Safe Way to Remove
When you remove a -dev package, the actual library it belongs to (e.g., libpulse0) usually stays on your system. You can safely run the
following:

sudo apt remove pkg-config libncursesw5-dev libfaad-dev libao-dev libasound2-dev libcddb2-dev libcdio-cdda-dev libdiscid-dev libavformat-dev libavcodec-dev libswresample-dev libflac-dev libjack-dev libmad0-dev libmodplug-dev libmpcdec-dev libsystemd-dev libopusfile-dev libpulse-dev libsamplerate0-dev libsndio-dev libvorbis-dev libwavpack-dev

⚠️ What to Avoid: apt autoremove
Do not run `sudo apt autoremove` immediately after this without checking the list carefully. 

Because you built cmus manually, apt does not know that your new /usr/local/bin/cmus depends on those libraries. If you run autoremove,
apt might think libraries like libmad0 or libfaad2 are no longer needed by anything and delete them, which will break your cmus
installation.

How to verify cmus is safe
After removing the packages, you can verify that cmus still has everything it needs by running:
 1 ldd /usr/local/bin/cmus
If you see any lines saying not found, it means a required library was accidentally removed. 

Recommendation: If you have plenty of disk space, keeping these packages installed doesn't hurt anything and makes it much easier if
you ever want to re-compile cmus with a new feature later.