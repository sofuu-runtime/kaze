import torch, json
x = torch.tensor([[0.0],[1.0],[2.0],[3.0]], dtype=torch.float32)
y = torch.tensor([[1.0],[3.0],[5.0],[7.0]], dtype=torch.float32)
w = torch.zeros(1,1, requires_grad=True)
b = torch.zeros(1, requires_grad=True)
opt = torch.optim.AdamW([w,b], lr=0.05, betas=(0.9,0.999), eps=1e-8, weight_decay=0.0)
losses=[]
for step in range(300):
    opt.zero_grad()
    pred = x @ w + b
    loss = ((pred - y)**2).mean()
    loss.backward()
    opt.step()
    losses.append(float(loss.item()))
print(json.dumps({"first":losses[0],"last":losses[-1],"w":float(w.item()),"b":float(b.item())}))
