const express = require("express");
const https = require("https");
const axios = require("axios");
const configStore = require("../lib/configStore");

const httpsAgent = new https.Agent({ rejectUnauthorized: false });

const router = express.Router();

const GROQ_ENDPOINT = "https://api.groq.com/openai/v1/chat/completions";
const DEFAULT_MODEL = "qwen/qwen3.8-27b";
const MAX_TOKENS_CAP = 250; // fast concise response for robot speech

/**
 * POST /api/chat
 * body: { messages: [{role, content}, ...], model?, temperature?, max_tokens? }
 *
 * The frontend NEVER sees or sends the API key. This endpoint resolves
 * the currently active key server-side (dynamic admin-configured key,
 * falling back to AI_API_KEY from the environment) and proxies the
 * request to the AI provider.
 */
router.post("/", async (req, res) => {
    const { messages, model, temperature, max_tokens } = req.body || {};

    if (!Array.isArray(messages) || messages.length === 0) {
        return res.status(400).json({ success: false, error: "messages array is required" });
    }

    const apiKey = configStore.getActiveApiKey();
    if (!apiKey) {
        try {
            console.log("[chat] Forwarding to cloud backend at https://navis-backend-fawn.onrender.com...");
            const cloudRes = await axios.post("https://navis-backend-fawn.onrender.com/api/chat", req.body, { timeout: 30000, httpsAgent });
            return res.json(cloudRes.data);
        } catch (cloudErr) {
            console.error("[chat] Cloud proxy error:", cloudErr.message);
            return res.status(503).json({
                success: false,
                error: "AI service is temporarily unavailable. Please contact the administrator.",
            });
        }
    }

    const targetModel = (model && model !== "openai/gpt-oss-20b" && model !== "llama-3.3-70b-versatile") ? model : DEFAULT_MODEL;

    try {
        const payload = {
            model: targetModel,
            messages,
            temperature: typeof temperature === "number" ? temperature : 0.7,
            max_tokens: Math.min(Number(max_tokens) || 400, MAX_TOKENS_CAP),
        };

        if (targetModel.includes("gpt-oss")) {
            payload.reasoning_effort = "low";
            payload.include_reasoning = false;
        }

        const response = await axios.post(
            GROQ_ENDPOINT,
            payload,
            {
                headers: {
                    "Content-Type": "application/json",
                    Authorization: `Bearer ${apiKey}`,
                },
                timeout: 20000,
                httpsAgent,
            }
        );

        const reply = response.data?.choices?.[0]?.message?.content;

        if (!reply || !reply.trim()) {
            // The model returned no visible content (e.g. it spent its whole
            // token budget on internal reasoning). Treat this the same as a
            // provider failure rather than sending an empty chat bubble.
            console.error("[chat] Model returned empty content:", JSON.stringify(response.data?.choices?.[0]));
            return res.status(502).json({
                success: false,
                error: "AI service is temporarily unavailable. Please contact the administrator.",
            });
        }

        return res.json({ success: true, reply });
    } catch (err) {
        const status = err.response?.status;
        // Log full detail server-side only; never forward provider error
        // bodies (which can include the key, account info, etc.) to the client.
        console.error("[chat] AI provider request failed:", status, err.response?.data || err.message);

        if (status === 401 || status === 403) {
            return res.status(503).json({
                success: false,
                error: "AI service is temporarily unavailable. Please contact the administrator.",
            });
        }
        if (status === 429) {
            return res.status(503).json({
                success: false,
                error: "AI service is busy right now. Please try again in a moment.",
            });
        }
        return res.status(502).json({
            success: false,
            error: "AI service is temporarily unavailable. Please contact the administrator.",
        });
    }
});

module.exports = router;