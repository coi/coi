export async function run({ page }) {
  const warned = [];
  page.on("console", (msg) => { if (msg.text().includes("unknown element handle")) warned.push(msg.text()); });
  await page.reload();
  await page.locator(".meter").waitFor();
  const cls = await page.locator(".meter").getAttribute("class");
  if (cls !== "meter low") throw new Error(`class after init: ${cls}`);
  await page.locator(".raise").click();
  await page.waitForFunction(() => document.querySelector(".meter")?.className === "meter", null, { timeout: 2000 });
  if (warned.length) throw new Error(`updates before the view: ${warned.join(", ")}`);
}
