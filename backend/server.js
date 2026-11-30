require("dotenv").config();

const express = require("express");
const axios = require("axios");
const cheerio = require("cheerio");
const cors = require("cors");

const chatRouter = require("./routes/chat");
const adminRouter = require("./routes/admin");

const path = require("path");
const os = require("os");

const app = express();

// Allow all origins (local network, APK, Vercel, etc.)
app.use(cors());

app.use(express.json({ limit: "1mb" }));
app.use(express.static(path.join(__dirname, "..")));

// Return active local IPv4 subnets so frontend auto-discovery scans the correct subnet first
app.get("/api/local-network", (req, res) => {
    const interfaces = os.networkInterfaces();
    const subnets = [];
    for (const name in interfaces) {
        for (const iface of interfaces[name]) {
            if (iface.family === "IPv4" && !iface.internal) {
                const parts = iface.address.split(".");
                if (parts.length === 4) {
                    subnets.push(`${parts[0]}.${parts[1]}.${parts[2]}`);
                }
            }
        }
    }
    res.json({ subnets });
});

// ── Existing endpoint (unchanged) ──────────────────────────────────
app.get("/fetch", async (req, res) => {

    const url = req.query.url;

    console.log("Fetching:", url);

    try {

        const response = await axios.get(url, {
            headers: {
                "User-Agent": "Mozilla/5.0"
            },
            timeout: 15000
        });

        console.log("Downloaded successfully");

        const $ = cheerio.load(response.data);

        $("script,style,nav,footer,header,noscript").remove();

        const text = $("body").text().replace(/\s+/g, " ").trim();

        console.log("Extracted text length:", text.length);

        res.json({
            success: true,
            text
        });

    } catch (err) {

        console.error("ERROR:", err.message);

        res.status(500).json({
            success: false,
            error: err.message
        });

    }

});

// ── New endpoints ───────────────────────────────────────────────────
// Chatbot proxy: frontend calls this, never the AI provider directly.
app.use("/api/chat", chatRouter);

// Admin: login + dynamic AI API key management.
app.use("/api/admin", adminRouter);

const http = require("http");
const { WebSocketServer } = require("ws");

const server = http.createServer(app);
const wss = new WebSocketServer({ server, path: "/ws" });

// ── Cloud WebSocket Relay State ─────────────────────────────────────
let robotSocket = null;
const controllerSockets = new Set();

function broadcastToControllers(data) {
    const msg = typeof data === "string" ? data : JSON.stringify(data);
    for (const client of controllerSockets) {
        if (client.readyState === 1) {
            client.send(msg);
        }
    }
}

wss.on("connection", (ws, req) => {
    const parsedUrl = new URL(req.url, "http://localhost");
    const role = parsedUrl.searchParams.get("role") || "controller";

    if (role === "robot") {
        console.log("[ws-relay] 🤖 Navis ESP32 Robot connected to Cloud Relay!");
        robotSocket = ws;
        broadcastToControllers({ type: "robot_status", connected: true });

        ws.on("message", (msg) => {
            broadcastToControllers(msg.toString());
        });

        ws.on("close", () => {
            console.log("[ws-relay] ⚠️ Navis ESP32 Robot disconnected from Cloud Relay.");
            if (robotSocket === ws) robotSocket = null;
            broadcastToControllers({ type: "robot_status", connected: false });
        });
    } else {
        controllerSockets.add(ws);
        // Inform controller of robot's online status
        ws.send(JSON.stringify({
            type: "robot_status",
            connected: Boolean(robotSocket && robotSocket.readyState === 1)
        }));

        ws.on("message", (msg) => {
            const str = msg.toString();
            if (robotSocket && robotSocket.readyState === 1) {
                robotSocket.send(str);
            }
        });

        ws.on("close", () => {
            controllerSockets.delete(ws);
        });
    }
});

app.get("/api/robot/status", (req, res) => {
    res.json({
        online: Boolean(robotSocket && robotSocket.readyState === 1),
        controllersCount: controllerSockets.size
    });
});

const PORT = process.env.PORT || 3000;
server.listen(PORT, () => {
    console.log(`Backend running with Cloud Relay on http://localhost:${PORT}`);
});
