#pragma once

#include <string>

// MAC-Adresse der Netzwerkkarte, über die der Server erreicht wird (für Wake-on-LAN durch den Server).
// serverUrl wie beim Plugin-Parameter --serverUrl, z.B. http://192.168.1.10:8080.
// Liefert aa:bb:cc:dd:ee:ff oder einen leeren String, wenn sie nicht ermittelt werden kann
// (Server nicht auflösbar, Netz noch nicht bereit, Loopback, ...). Fehler werden nicht geloggt.
std::string DetectMacAddress(const std::string& serverUrl);

// Prüft und normiert eine MAC-Adresse auf aa:bb:cc:dd:ee:ff (':' oder '-' als Trenner, Groß-/Kleinschreibung egal).
// Liefert einen leeren String bei ungültiger Eingabe.
std::string NormalizeMacAddress(const std::string& mac);
