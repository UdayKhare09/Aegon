package com.teamzemo.aegon;

import java.util.Collection;

/**
 * Per-listener wire protocol flags matching Aegon C++ {@code aegon::http::Protocol}.
 */
public enum Protocol {
    H1(1 << 0),
    H1_TLS(1 << 1),
    H2C(1 << 2),
    H2(1 << 3),
    H3(1 << 4);

    private final int mask;

    Protocol(int mask) {
        this.mask = mask;
    }

    public int mask() {
        return mask;
    }

    public static byte toMask(Collection<Protocol> protocols) {
        int m = 0;
        for (Protocol p : protocols) {
            if (p != null) {
                m |= p.mask;
            }
        }
        return (byte) m;
    }
}
