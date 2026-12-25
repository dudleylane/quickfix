/* GNU ld script, installed as libquickfix.so: -lquickfix is the old name of -ldudleylane-quickfix (#330).
   Not a symbolic link, because ldconfig takes one with this name for a file of the library, and then does
   not switch programs to a newer version when that is installed. */
INPUT(-ldudleylane-quickfix)
