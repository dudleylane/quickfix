#!/bin/sh
# Regenerates the Java binding (#148): QuickfixJava.cpp and QuickfixJava.h here, and the classes under
# swig/. Run from this directory, as CI does; commit what it writes. The directory is emptied first, so a
# class SWIG no longer generates does not linger.
set -e
out=swig/com/dudleylane/quickfix
rm -rf swig
mkdir -p "$out"
swig -I../C++ -D__cpp_noexcept_function_type -DHAVE_SSL=1 -DHAVE_MYSQL -DHAVE_POSTGRESQL \
    -java -c++ -package com.dudleylane.quickfix -outdir "$out" -o QuickfixJava.cpp quickfix.i

# #199: a callback's Message is a non-owning proxy of the engine's own object, reused on the next parse and freed
# when its thread exits; the views a callback takes of it must be ended when it returns. SWIG's Java directors
# upcall through the static SwigDirector_Application_* glue in quickfixJNI.java, and SWIG 4.3.0 has no
# javadirectorin pre/post to wrap the Message-bearing ones. Wrap them here: mark the proxy (Views.beginCallback)
# and end it and its views in a finally (Views.endCallback), which runs on the normal return and on the FIX
# exceptions the engine expects -- they propagate as Java exceptions through the glue before the C++
# director:except sees them. Known form: SWIG 4.3.0, whose each upcall is one line
# `    jself.<method>(new Message(arg0, false), SessionID.swigShare(arg1));`. That form is wrapped; fail unless the
# 4 Message callbacks are wrapped and none is left unwrapped, so a SWIG that changes the glue is read against #199.
python3 - "$(swig -version | sed -n 's/^SWIG Version //p')" <<'EOF' || exit 1
import sys

version = sys.argv[1]
methods = ('toAdmin', 'toApp', 'fromAdmin', 'fromApp')
path = 'swig/com/dudleylane/quickfix/quickfixJNI.java'


def fail(why):
    sys.exit(f"swig.sh: SWIG {version}'s Java Application director glue: {why} -- read it against #199 and update "
             "this script")


with open(path) as f:
    text = f.read()
wrapped = 0
for method in methods:
    old = f'    jself.{method}(new Message(arg0, false), SessionID.swigShare(arg1));\n'
    new = (f'    Message swigCallbackMessage = Views.beginCallback(new Message(arg0, false));\n'
           f'    try {{\n'
           f'      jself.{method}(swigCallbackMessage, SessionID.swigShare(arg1));\n'
           f'    }} finally {{\n'
           f'      Views.endCallback(swigCallbackMessage);\n'
           f'    }}\n')
    count = text.count(old)
    if count != 1:
        fail(f'expected one unwrapped {method} upcall, found {count}')
    text = text.replace(old, new)
    wrapped += 1
if wrapped != len(methods):
    fail(f'wrapped {wrapped} callbacks, expected {len(methods)}')
if 'new Message(arg0, false), SessionID.swigShare' in text:
    fail('a Message callback upcall is still unwrapped')
begin, end = text.count('Views.beginCallback'), text.count('Views.endCallback')
if begin != len(methods) or end != len(methods):
    fail(f'beginCallback/endCallback counts are {begin}/{end}, expected {len(methods)}/{len(methods)}')
with open(path, 'w') as f:
    f.write(text)
print(f"swig.sh: wrapped {wrapped} Java Application director upcalls to end their callback views (#199)")
EOF
