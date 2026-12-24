package main

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"
)

const usageText = "usage: bugreports [serve | health | backup [--no-zips] | restore]"

func serve(c config) error {
	release, err := lockData(c.dir)
	if err != nil {
		return err
	}
	defer release()
	s, err := openServer(c)
	if err != nil {
		return err
	}
	defer s.db.Close()
	uploads, err := net.Listen("tcp", c.uploadAddr)
	if err != nil {
		return err
	}
	defer uploads.Close()
	dashboard, err := net.Listen("tcp", c.dashboardAddr)
	if err != nil {
		return err
	}
	defer dashboard.Close()
	stopping, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	working := make(chan struct{})
	go func() {
		defer close(working)
		s.work(stopping)
	}()
	go s.sweepEvery(stopping, 10*time.Minute)
	servers := []*http.Server{newHTTPServer(s.uploadHandler()), newHTTPServer(s.dashboardHandler())}
	errs := make(chan error, len(servers))
	go func() { errs <- servers[0].Serve(uploads) }()
	go func() { errs <- servers[1].Serve(dashboard) }()
	log.Printf("uploads on %s, dashboard on %s", uploads.Addr(), dashboard.Addr())
	switch s.login.(type) {
	case noLogin:
		log.Print("the dashboard refuses every request until Cloudflare Access is configured")
	case localLogin:
		log.Print("the dashboard accepts anyone on this computer, for development only")
	}
	select {
	case err = <-errs:
		stop()
	case <-stopping.Done():
	}
	drain, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for _, server := range servers {
		if server.Shutdown(drain) != nil {
			_ = server.Close()
		}
	}
	<-working
	return err
}

func checkHealth(addresses ...string) error {
	client := http.Client{Timeout: 3 * time.Second}
	for _, address := range addresses {
		host, port, err := net.SplitHostPort(address)
		if err != nil {
			return err
		}
		if ip := net.ParseIP(host); host == "" || (ip != nil && ip.IsUnspecified()) {
			host = "127.0.0.1"
		}
		res, err := client.Get("http://" + net.JoinHostPort(host, port) + "/healthz")
		if err != nil {
			return err
		}
		res.Body.Close()
		if res.StatusCode != http.StatusOK {
			return fmt.Errorf("health check on port %s returned HTTP %d", port, res.StatusCode)
		}
	}
	return nil
}

func run(args []string) error {
	command := "serve"
	if len(args) != 0 {
		command = args[0]
	}
	switch {
	case command == "read-zip" && len(args) == 1:
		return readZIPCommand()
	case command == "serve" && len(args) <= 1:
		c, err := configFromEnv()
		if err != nil {
			return err
		}
		return serve(c)
	case command == "health" && len(args) == 1:
		c, err := configFromEnv()
		if err != nil {
			return err
		}
		return checkHealth(c.uploadAddr, c.dashboardAddr)
	case command == "backup" && (len(args) == 1 || (len(args) == 2 && args[1] == "--no-zips")):
		return writeBackup(context.Background(), dataDir(), len(args) == 1, os.Stdout)
	case command == "restore" && len(args) == 1:
		release, err := lockData(dataDir())
		if err != nil {
			return err
		}
		defer release()
		return restoreBackup(context.Background(), dataDir(), os.Stdin)
	}
	return errors.New(usageText)
}

func main() {
	log.SetFlags(0)
	if err := run(os.Args[1:]); err != nil {
		log.Fatal(err)
	}
}
