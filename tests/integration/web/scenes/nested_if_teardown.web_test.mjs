export async function run({ page }) {
  const warned = [];
  page.on("console", (msg) => { if (msg.text().includes("unknown element handle")) warned.push(msg.text()); });
  const count = (sel) => page.locator(sel).count();
  await page.locator(".kitchen").waitFor();
  await page.locator(".toggle").click();
  await page.locator(".game").waitFor();
  if (await count(".home")) throw new Error("home still shown");
  await page.locator(".toggle").click();
  await page.locator(".kitchen").waitFor();
  await page.locator(".next").click();
  await page.locator(".bath .dot").waitFor();
  await page.locator(".toggle").click();
  await page.locator(".game").waitFor();
  await page.locator(".toggle").click();
  await page.locator(".bath .dot").waitFor();
  if (await count(".kitchen")) throw new Error("kitchen came back in the bath");
  if (warned.length) throw new Error(`removed twice or never made: ${warned.join(", ")}`);
}
