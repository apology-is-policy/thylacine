// go-net: the GOOS=thylacine Stage 3c probe -- a self-contained TCP round-trip
// over netd's /net, exercising the full plan9-shaped net stack:
//
//   net.Listen  -> queryCS1(/net/cs) -> open clone -> announce <ip>!<port>
//   net.Dial    -> queryCS1(/net/cs) -> open clone -> connect <ip>!<port> -> data
//   Accept      -> open /net/<proto>/N/listen (blocking, deferred 9P reply)
//   Read/Write  -> /net/<proto>/N/data
//
// The listener binds an EXPLICIT 127.0.0.1 endpoint, which netd migrates onto
// the resident `lo` stack (net-8a), so the whole exchange stays in-guest with
// no NIC. This is the net-8b native round-trip, driven by the Go net package.
// Then the same on every address and a port netd picks, for TCP and UDP.
//
// The blocking accept-open and the blocking data Read ride the Stage-3b
// entersyscall-wrapped Syscall path: while one goroutine parks in the SVC the
// runtime keeps scheduling the others (and GC can stop the world).
package main

import (
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"time"
)

const addr = "127.0.0.1:9099"

func fail(stage string, err error) {
	fmt.Printf("go-net: FAIL at %s: %v\n", stage, err)
	os.Exit(1)
}

func main() {
	// Watchdog: any hang in the dial/accept/data path (e.g. an accept that
	// never completes) fails the boot fast and loud instead of stalling the
	// test harness to its own timeout.
	time.AfterFunc(20*time.Second, func() {
		fmt.Println("go-net: TIMEOUT (round-trip did not complete)")
		os.Exit(1)
	})

	msg := []byte("go net stage 3c over /net")

	// Listen first: net.Listen returns only after the `announce` ctl write
	// lands, so the listener is armed before we dial -- no connect-before-
	// announce race.
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		fail("listen", err)
	}
	defer ln.Close()
	fmt.Printf("go-net: listening on %s\n", ln.Addr())

	srvErr := make(chan error, 1)
	go func() {
		c, err := ln.Accept()
		if err != nil {
			srvErr <- fmt.Errorf("accept: %w", err)
			return
		}
		defer c.Close()
		buf := make([]byte, len(msg))
		if _, err := io.ReadFull(c, buf); err != nil {
			srvErr <- fmt.Errorf("server read: %w", err)
			return
		}
		if _, err := c.Write(buf); err != nil {
			srvErr <- fmt.Errorf("server echo: %w", err)
			return
		}
		srvErr <- nil
	}()

	c, err := net.Dial("tcp", addr)
	if err != nil {
		fail("dial", err)
	}
	defer c.Close()
	fmt.Printf("go-net: dialed %s -> %s (local %s)\n", addr, c.RemoteAddr(), c.LocalAddr())

	if _, err := c.Write(msg); err != nil {
		fail("client write", err)
	}
	rbuf := make([]byte, len(msg))
	if _, err := io.ReadFull(c, rbuf); err != nil {
		fail("client read", err)
	}
	if err := <-srvErr; err != nil {
		fail("server", err)
	}

	if string(rbuf) != string(msg) {
		fail("verify", fmt.Errorf("got %q want %q", rbuf, msg))
	}
	fmt.Printf("go-net: round-trip OK (%q)\n", rbuf)
	anyAddress()
	anyAddressPacket()
	noSuchName()
	fmt.Println("go-net: STAGE 3c OK")
}

// loopback is where a listener on every address, a, is reached from here.
func loopback(stage string, a net.Addr) string {
	host, port, err := net.SplitHostPort(a.String())
	if ip := net.ParseIP(host); err != nil || ip == nil || !ip.IsUnspecified() || port == "0" {
		fail(stage, fmt.Errorf("%q is not every address and a port: %v", a, err))
	}
	return net.JoinHostPort("127.0.0.1", port)
}

// noSuchName asks for what netd refuses by itself: no name, or nobody known to ask.
func noSuchName() {
	addrs, err := net.LookupHost("a..b")
	var d *net.DNSError
	if !errors.As(err, &d) || !(d.IsNotFound || d.IsTemporary) || d.Name != "a..b" {
		fail("a name that is none", fmt.Errorf("%q, %v", addrs, err))
	}
	fmt.Printf("go-net: a name that is none OK (%v)\n", err)
}

func anyAddress() {
	ln, err := net.Listen("tcp", ":0")
	if err != nil {
		fail("listen on every address", err)
	}
	defer ln.Close()
	c, err := net.Dial("tcp", loopback("listen on every address", ln.Addr()))
	if err != nil {
		fail("dial of any port", err)
	}
	defer c.Close()
	s, err := ln.Accept()
	if err != nil {
		fail("accept on any port", err)
	}
	defer s.Close()
	if _, err := s.Write([]byte("t")); err != nil {
		fail("write from any port", err)
	}
	b := make([]byte, 1)
	if _, err := io.ReadFull(c, b); err != nil || b[0] != 't' {
		fail("read from any port", fmt.Errorf("%q, %v", b, err))
	}
	fmt.Printf("go-net: a listener on every address OK (%s)\n", ln.Addr())
}

func anyAddressPacket() {
	s, err := net.ListenPacket("udp", ":0")
	if err != nil {
		fail("packets on every address", err)
	}
	defer s.Close()
	c, err := net.Dial("udp", loopback("packets on every address", s.LocalAddr()))
	if err != nil {
		fail("dial of packets", err)
	}
	defer c.Close()
	if _, err := c.Write([]byte("ask")); err != nil {
		fail("a packet out", err)
	}
	b := make([]byte, 16)
	n, from, err := s.ReadFrom(b)
	if err != nil || string(b[:n]) != "ask" {
		fail("a packet in", fmt.Errorf("%q, %v", b[:n], err))
	}
	if _, err := s.WriteTo([]byte("tell"), from); err != nil {
		fail("a packet back", err)
	}
	if n, err = c.Read(b); err != nil || string(b[:n]) != "tell" {
		fail("a packet home", fmt.Errorf("%q, %v", b[:n], err))
	}
	fmt.Printf("go-net: packets on every address OK (%s)\n", s.LocalAddr())
}
