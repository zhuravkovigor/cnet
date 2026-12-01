package main

import (
	"errors"
	"fmt"
	"io"
	"net"
	"os"
)

func echo(connection *net.TCPConn) error {
	defer connection.Close()
	if err := connection.SetNoDelay(false); err != nil {
		return err
	}
	var buffer [8192]byte
	for {
		count, err := connection.Read(buffer[:])
		if count > 0 {
			if _, writeErr := connection.Write(buffer[:count]); writeErr != nil {
				return writeErr
			}
		}
		if err != nil {
			return err
		}
	}
}

func main() {
	listener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		panic(err)
	}
	defer listener.Close()
	fmt.Println(listener.Addr().(*net.TCPAddr).Port)
	for {
		connection, err := listener.AcceptTCP()
		if err != nil {
			panic(err)
		}
		go func() {
			if err := echo(connection); err != nil && !errors.Is(err, io.EOF) {
				fmt.Fprintln(os.Stderr, err)
			}
		}()
	}
}
