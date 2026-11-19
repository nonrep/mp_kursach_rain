package main

import (
	"encoding/json"
	"flag"
	"io"
	"log"
	"net/http"
	"time"
)

type Reading struct {
	UptimeMS          uint32   `json:"uptime_ms"`
	TemperatureC      *float64 `json:"temperature_c"`
	HumidityPct       *float64 `json:"humidity_pct"`
	PressurePa        *float64 `json:"pressure_pa"`
	PressureMmHg      *float64 `json:"pressure_mmhg"`
	RainADC           int      `json:"rain_adc"`
	PlateWet          bool     `json:"plate_wet"`
	RainRisk          string   `json:"rain_risk"`
	TrendReady        bool     `json:"trend_ready"`
	DPHpaH            *float64 `json:"dp_hpa_h"`
	WarmupMinutesLeft uint32   `json:"warmup_minutes_left"`
	BMEOK             bool     `json:"bme_ok"`
	OLEDOK            bool     `json:"oled_ok"`
	WiFiRSSIDbm       int      `json:"wifi_rssi_dbm"`
	Error             string   `json:"error"`
}

func dataHandler(logger *log.Logger) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		r.Body = http.MaxBytesReader(w, r.Body, 4096)
		defer r.Body.Close()
		decoder := json.NewDecoder(r.Body)
		decoder.DisallowUnknownFields()
		var reading *Reading
		if err := decoder.Decode(&reading); err != nil || reading == nil {
			http.Error(w, "invalid JSON reading", http.StatusBadRequest)
			return
		}
		if err := decoder.Decode(new(any)); err != io.EOF {
			http.Error(w, "expected one JSON object", http.StatusBadRequest)
			return
		}
		if reading.RainRisk == "" || reading.RainADC < 0 || reading.RainADC > 4095 ||
			(reading.BMEOK && (reading.TemperatureC == nil || reading.HumidityPct == nil ||
				reading.PressurePa == nil || reading.PressureMmHg == nil)) ||
			(reading.TrendReady && reading.DPHpaH == nil) {
			http.Error(w, "missing or inconsistent reading fields", http.StatusBadRequest)
			return
		}
		data, _ := json.Marshal(reading)
		logger.Printf("from=%s %s", r.RemoteAddr, data)
		w.WriteHeader(http.StatusNoContent)
	}
}

func main() {
	addr := flag.String("addr", ":8080", "HTTP listen address (all interfaces by default)")
	flag.Parse()
	mux := http.NewServeMux()
	mux.HandleFunc("/data", dataHandler(log.Default()))
	server := &http.Server{
		Addr: *addr, Handler: mux,
		ReadHeaderTimeout: 3 * time.Second,
		ReadTimeout:       5 * time.Second,
		WriteTimeout:      5 * time.Second,
		IdleTimeout:       30 * time.Second,
	}
	log.Fatal(server.ListenAndServe())
}
