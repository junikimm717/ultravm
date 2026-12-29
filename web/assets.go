// SPDX-License-Identifier: GPL-2.0-only
// This file serves the page and the files it uses.
//
// Proxies and browsers can keep files for hours, whatever we tell them: Cloudflare does so with
// scripts by default. After an update, visitors would get a mix of old and new files. So the paths
// of all files except the page contain a checksum of their contents, and change with them.

package main

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"embed"
	"encoding/hex"
	"io"
	"io/fs"
	"log"
	"mime"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
)

//go:embed static
var embedded embed.FS

var compressed sync.Map // from the version and path of a file to its contents

const (
	pageName = "index.html"
	// The page refers to its files with this in front, which is where the checksum goes
	assetPrefix = "assets/"
)

// During development, changes to the page show after a reload.
func pageFiles() fs.FS {
	if directory, ok := repository(); ok {
		return os.DirFS(filepath.Join(directory, "web/static"))
	}
	files, err := fs.Sub(embedded, "static")
	if err != nil {
		log.Fatal(err)
	}
	return files
}

func checksum(files fs.FS) (string, error) {
	sum := sha256.New()
	err := fs.WalkDir(files, ".", func(path string, entry fs.DirEntry, err error) error {
		if err != nil || entry.IsDir() {
			return err
		}
		file, err := files.Open(path)
		if err != nil {
			return err
		}
		defer file.Close()
		io.WriteString(sum, path+"\x00")
		_, err = io.Copy(sum, file)
		return err
	})
	return hex.EncodeToString(sum.Sum(nil))[:16], err
}

func servePage(w http.ResponseWriter, r *http.Request) {
	files := pageFiles()
	page, err := fs.ReadFile(files, pageName)
	if err != nil {
		http.Error(w, "the page is missing", http.StatusInternalServerError)
		return
	}
	version, err := checksum(files)
	if err != nil {
		http.Error(w, "cannot read the files of the page", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	versioned := []byte(`"` + assetPrefix + version + "/")
	w.Write(bytes.ReplaceAll(page, []byte(`"`+assetPrefix), versioned))
}

func serveAsset(w http.ResponseWriter, r *http.Request) {
	files := pageFiles()
	version, err := checksum(files)
	if err != nil || r.PathValue("version") != version {
		// Not the current file instead: it may not fit to the page that asks for it
		w.Header().Set("Cache-Control", "no-store")
		http.NotFound(w, r)
		return
	}
	path := r.PathValue("path")
	if info, err := fs.Stat(files, path); err != nil || info.IsDir() {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Cache-Control", "private, max-age=31536000, immutable")
	w.Header().Set("Vary", "Accept-Encoding")
	if strings.Contains(r.Header.Get("Accept-Encoding"), "gzip") {
		serveCompressed(w, files, path, version)
		return
	}
	http.ServeFileFS(w, r, files, path)
}

// serveCompressed matters where the server's upload is slow, as at home.
func serveCompressed(w http.ResponseWriter, files fs.FS, path, version string) {
	key := version + "/" + path
	data, isKnown := compressed.Load(key)
	if !isKnown {
		plain, err := fs.ReadFile(files, path)
		if err != nil {
			http.Error(w, "cannot read the file", http.StatusInternalServerError)
			return
		}
		var buffer bytes.Buffer
		writer := gzip.NewWriter(&buffer)
		writer.Write(plain) // writing to memory does not fail
		writer.Close()
		data, _ = compressed.LoadOrStore(key, buffer.Bytes())
	}
	w.Header().Set("Content-Type", mime.TypeByExtension(filepath.Ext(path)))
	w.Header().Set("Content-Encoding", "gzip")
	w.Write(data.([]byte))
}
