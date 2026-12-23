#pragma once

#include <string>

// MAC-Adresse der Netzwerkkarte, über die der Server erreicht wird (für Wake-on-LAN durch den Server).
// serverUrl wie beim Plugin-Parameter --serverUrl, z.B. http://192.168.1.10:8080.
// Liefert aa:bb:cc:dd:ee:ff oder einen leeren String, wenn sie nicht ermittelt werden kann
// (Server nicht auflösbar, Netz noch nicht bereit, Loopback, ...). Fehler werden nicht geloggt.
std::string DetectMacAddress(const std::string& serverUrl);

// Wake-on-LAN-Zustand der Netzwerkkarte mit dieser MAC-Adresse (aa:bb:cc:dd:ee:ff): "on" = weckt den Rechner,
// "off" = die Karte kann es, ist aber nicht eingeschaltet, "unsupported" = die Karte (bzw. ihr Treiber) kann es nicht.
// Leer, wenn es sich nicht ermitteln lässt (keine Karte mit dieser MAC, virtuelle Karte, Fehler).
// Zuerst wie "ethtool <if>" ("Wake-on: g" = Magic Packet); das braucht CAP_NET_ADMIN. Ohne diese Rechte (VDR läuft
// nicht als root) aus /sys/class/net/<if>/device/power/wakeup ("enabled"/"disabled"), das die üblichen Treiber beim
// Ein- und Ausschalten von WOL mitführen.
std::string DetectWakeOnLan(const std::string& mac);

// Prüft und normiert eine MAC-Adresse auf aa:bb:cc:dd:ee:ff (':' oder '-' als Trenner, Groß-/Kleinschreibung egal).
// Liefert einen leeren String bei ungültiger Eingabe.
std::string NormalizeMacAddress(const std::string& mac);
