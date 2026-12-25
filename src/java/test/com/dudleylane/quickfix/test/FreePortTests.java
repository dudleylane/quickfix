package com.dudleylane.quickfix.test;

import java.io.IOException;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Set;

/**
 * Fixture.freePort(), which the tests draw their ports from (#309). The core runs on a scripted probe and a set of its
 * own, so what earlier tests drew through freePort() cannot change what these tests see.
 */
public class FreePortTests {
    /** Checks that freePortFrom, called once for each port in drawn, returns them, using up the probe's answers. */
    static void draws(List<Integer> answers, List<Integer> drawn) throws IOException {
        Iterator<Integer> asked = answers.iterator();
        Set<Integer> handedOut = new HashSet<>();
        for (int port : drawn) {
            Check.equal(port, Fixture.freePortFrom(asked::next, handedOut), "the port drawn from " + answers);
        }
        Check.isTrue(!asked.hasNext(), "every answer of " + answers + " was asked for");
    }

    public void testAPortTheProbeRepeatsIsDrawnAgain() throws Exception {
        // As two back-to-back bind(0) probes sometimes answer: the same port twice in a row.
        draws(List.of(40001, 40001, 40003), List.of(40001, 40003));
    }

    public void testAPortHandedOutEarlierIsNotHandedOutAgain() throws Exception {
        draws(List.of(40005, 40007, 40005, 40009), List.of(40005, 40007, 40009));
    }

    public void testAProbeThatOnlyRepeatsIsAnError() {
        Set<Integer> handedOut = new HashSet<>(List.of(40011));
        Check.raises(IllegalStateException.class, () -> Fixture.freePortFrom(() -> 40011, handedOut));
    }

    public void testFreePortsAreAllDifferent() throws Exception {
        // The system chooses among thousands of ports: 1,000 draws that forgot the earlier ones would repeat dozens.
        Set<Integer> ports = new HashSet<>();
        for (int i = 0; i < 1000; ++i) {
            ports.add(Fixture.freePort());
        }
        Check.equal(1000, ports.size(), "different ports in 1,000 draws");
    }
}
